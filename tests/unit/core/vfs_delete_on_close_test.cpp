// NT delete on close through the VFS: an entry set for deletion (FileDispositionInformation,
// FILE_DELETE_ON_CLOSE) goes when the last File open on it is destroyed.
//
// The case that found it: Forza Motorsport 4 saves a photo as a folder (photo:\<name>\) holding
// image@<capture time>User, metadata and thumb. Saving over a name, or deleting a photo, deletes
// the old files and the folder (open, set for deletion, close - the guest's DeleteFile and
// RemoveDirectory). With the deletion never carried out, the old image stayed beside the new one
// and the game, which takes a folder's picture by the name "image*", showed it as corrupted.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/vfs.h>
#include <rex/thread/mutex.h>

using rex::X_STATUS;
using rex::filesystem::FileAccess;
using rex::filesystem::FileAction;
using rex::filesystem::FileDisposition;
using rex::filesystem::HostPathDevice;
using rex::filesystem::VirtualFileSystem;

namespace {

constexpr std::string_view kMountPath = "\\PhotoStore";
constexpr std::string_view kSymlink = "photo:";

class ScopedPhotoStore {
 public:
  ScopedPhotoStore() {
    root_ = std::filesystem::temp_directory_path() /
            ("rexglue_vfs_delete_on_close_" + std::to_string(counter_++));
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
    std::filesystem::create_directories(root_ / "PinkLambo", ec);
    WriteHost("PinkLambo/image@030920261109204501User", "old picture");
    WriteHost("PinkLambo/metadata", "old metadata");
    WriteHost("PinkLambo/thumb", "old thumb");
    WriteHost("loose.dat", "AAAA");

    auto device = std::make_unique<HostPathDevice>(kMountPath, root_, false, true);
    REQUIRE(device->Initialize());
    REQUIRE(vfs_.RegisterDevice(std::move(device)));
    REQUIRE(vfs_.RegisterSymbolicLink(kSymlink, kMountPath));
  }

  ~ScopedPhotoStore() {
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
  }

  VirtualFileSystem& vfs() { return vfs_; }
  const std::filesystem::path& root() const { return root_; }

  void WriteHost(std::string_view relative, std::string_view text) {
    FILE* file = rex::filesystem::OpenFile(root_ / relative, "wb");
    REQUIRE(file != nullptr);
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
  }

  // Opens an existing file or directory, as the guest's DeleteFile / RemoveDirectory do.
  rex::filesystem::File* Open(std::string_view path, bool is_directory = false) {
    rex::filesystem::File* file = nullptr;
    FileAction action = FileAction::kDoesNotExist;
    X_STATUS status = vfs_.OpenFile(nullptr, path, FileDisposition::kOpen, FileAccess::kGenericRead,
                                    is_directory, !is_directory, &file, &action);
    REQUIRE(status == X_STATUS_SUCCESS);
    REQUIRE(file != nullptr);
    return file;
  }

  // Open, set for deletion, close: one guest DeleteFile / RemoveDirectory.
  void Delete(std::string_view path, bool is_directory = false) {
    rex::filesystem::File* file = Open(path, is_directory);
    file->entry()->SetForDeletion(true);
    file->Destroy();
  }

  X_STATUS Create(std::string_view path, FileDisposition disposition, bool is_directory = false) {
    rex::filesystem::File* file = nullptr;
    FileAction action = FileAction::kDoesNotExist;
    const uint32_t access = is_directory ? FileAccess::kGenericRead : FileAccess::kGenericWrite;
    X_STATUS status = vfs_.OpenFile(nullptr, path, disposition, access, is_directory,
                                    !is_directory, &file, &action);
    if (file) {
      file->Destroy();
    }
    return status;
  }

  std::set<std::string> HostNames(std::string_view relative) const {
    std::set<std::string> names;
    for (const auto& item : std::filesystem::directory_iterator(root_ / relative)) {
      names.insert(item.path().filename().string());
    }
    return names;
  }

 private:
  static int counter_;
  std::filesystem::path root_;
  VirtualFileSystem vfs_;
};

int ScopedPhotoStore::counter_ = 0;

}  // namespace

TEST_CASE("VFS delete on close removes a file when it closes", "[filesystem][vfs]") {
  ScopedPhotoStore store;
  store.Delete("photo:\\loose.dat");

  CHECK_FALSE(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(store.vfs().ResolvePath("photo:\\loose.dat") == nullptr);
  // Made again under the same name: a new, undeleted file.
  CHECK(store.Create("photo:\\loose.dat", FileDisposition::kCreate) == X_STATUS_SUCCESS);
  CHECK(std::filesystem::exists(store.root() / "loose.dat"));
}

TEST_CASE("VFS delete on close waits for the last handle", "[filesystem][vfs]") {
  ScopedPhotoStore store;
  rex::filesystem::File* reader = store.Open("photo:\\loose.dat");
  CHECK(reader->entry()->open_files() == 1);

  store.Delete("photo:\\loose.dat");
  CHECK(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(reader->entry()->open_files() == 1);

  // NT: no new open while the delete is pending.
  rex::filesystem::File* late = nullptr;
  FileAction action = FileAction::kOpened;
  CHECK(store.vfs().OpenFile(nullptr, "photo:\\loose.dat", FileDisposition::kOverwriteIf,
                             FileAccess::kGenericWrite, false, true, &late,
                             &action) == X_STATUS_DELETE_PENDING);
  CHECK(late == nullptr);

  reader->Destroy();
  CHECK_FALSE(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(store.vfs().ResolvePath("photo:\\loose.dat") == nullptr);
}

TEST_CASE("VFS delete on close: a cleared flag keeps the file", "[filesystem][vfs]") {
  ScopedPhotoStore store;
  rex::filesystem::File* file = store.Open("photo:\\loose.dat");
  file->entry()->SetForDeletion(true);
  file->entry()->SetForDeletion(false);
  file->Destroy();
  CHECK(std::filesystem::exists(store.root() / "loose.dat"));

  // A file never set for deletion is kept by every close.
  store.Open("photo:\\loose.dat")->Destroy();
  CHECK(std::filesystem::exists(store.root() / "loose.dat"));
}

TEST_CASE("VFS delete on close keeps a directory that is not empty", "[filesystem][vfs]") {
  ScopedPhotoStore store;
  store.Delete("photo:\\PinkLambo", true);
  CHECK(std::filesystem::exists(store.root() / "PinkLambo" / "metadata"));
  CHECK(store.HostNames("PinkLambo").size() == 3);
  CHECK(store.vfs().ResolvePath("photo:\\PinkLambo\\thumb") != nullptr);
}

TEST_CASE("VFS delete on close: a photo saved over the same name holds one picture",
          "[filesystem][vfs]") {
  ScopedPhotoStore store;
  // The old photo's files, then its folder.
  store.Delete("photo:\\PinkLambo\\image@030920261109204501User");
  store.Delete("photo:\\PinkLambo\\metadata");
  store.Delete("photo:\\PinkLambo\\thumb");
  store.Delete("photo:\\PinkLambo", true);
  CHECK_FALSE(std::filesystem::exists(store.root() / "PinkLambo"));
  CHECK(store.vfs().ResolvePath("photo:\\PinkLambo") == nullptr);

  // The new photo under the same name.
  CHECK(store.Create("photo:\\PinkLambo", FileDisposition::kCreate, true) == X_STATUS_SUCCESS);
  CHECK(store.Create("photo:\\PinkLambo\\image@031020261114170000User",
                     FileDisposition::kOverwriteIf) == X_STATUS_SUCCESS);
  CHECK(store.Create("photo:\\PinkLambo\\metadata", FileDisposition::kOverwriteIf) ==
        X_STATUS_SUCCESS);
  CHECK(store.Create("photo:\\PinkLambo\\thumb", FileDisposition::kOverwriteIf) ==
        X_STATUS_SUCCESS);
  CHECK(store.HostNames("PinkLambo") ==
        std::set<std::string>{"image@031020261114170000User", "metadata", "thumb"});
  CHECK(store.vfs().ResolvePath("photo:\\PinkLambo")->child_count() == 3);
}

TEST_CASE("VFS delete on close: an open racing the last close never takes the entry",
          "[filesystem][vfs]") {
  ScopedPhotoStore store;
  rex::filesystem::File* deleter = store.Open("photo:\\loose.dat");
  deleter->entry()->SetForDeletion(true);

  // The last close starts on another thread while this one holds the global critical region,
  // as an open on another guest thread does from its lookup until its File is counted.
  std::atomic<bool> closed{false};
  std::thread closer;
  {
    auto global_lock = rex::thread::global_critical_region::AcquireDirect();
    closer = std::thread([&] {
      deleter->Destroy();
      closed.store(true);
    });
    // Time for the close to reach the region (it cannot pass it).
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(closed.load());
    // The close has not counted itself out: the delete is still pending, and the open is refused
    // instead of taking an entry the close deletes once the region is free.
    rex::filesystem::File* late = nullptr;
    FileAction action = FileAction::kOpened;
    CHECK(store.vfs().OpenFile(nullptr, "photo:\\loose.dat", FileDisposition::kOverwriteIf,
                               FileAccess::kGenericWrite, false, true, &late,
                               &action) == X_STATUS_DELETE_PENDING);
    CHECK(late == nullptr);
  }
  closer.join();
  CHECK(closed.load());
  CHECK_FALSE(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(store.vfs().ResolvePath("photo:\\loose.dat") == nullptr);

  // Written again under the name: a new file, which its own close keeps.
  CHECK(store.Create("photo:\\loose.dat", FileDisposition::kOverwriteIf) == X_STATUS_SUCCESS);
  CHECK(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(store.vfs().ResolvePath("photo:\\loose.dat") != nullptr);
}

TEST_CASE("VFS delete on close: opens and deletes on two threads", "[filesystem][vfs]") {
  // One thread writes and deletes a thumbnail over and over (as a profile save does), the other
  // opens it whenever it can. Every open is refused, finds nothing or gets the live entry; at the
  // end the tree and the host agree.
  ScopedPhotoStore store;
  constexpr std::string_view kPath = "photo:\\thumb.dat";
  constexpr int kRounds = 300;
  std::atomic<bool> done{false};
  std::atomic<int> unexpected{0};

  std::thread opener([&] {
    while (!done.load()) {
      rex::filesystem::File* file = nullptr;
      FileAction action = FileAction::kDoesNotExist;
      const X_STATUS status = store.vfs().OpenFile(nullptr, kPath, FileDisposition::kOpen,
                                                   FileAccess::kGenericRead, false, true, &file,
                                                   &action);
      if (status == X_STATUS_SUCCESS) {
        if (!file || file->entry()->open_files() == 0) {
          unexpected.fetch_add(1);
        }
        if (file) {
          file->Destroy();
        }
      } else if (status != X_STATUS_NO_SUCH_FILE && status != X_STATUS_DELETE_PENDING) {
        unexpected.fetch_add(1);
      }
      // A breath between opens: a loop that takes the global critical region back at once can keep
      // the other thread from ever getting it (the region's mutex is not fair).
      std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
  });

  for (int round = 0; round < kRounds; ++round) {
    rex::filesystem::File* file = nullptr;
    FileAction action = FileAction::kDoesNotExist;
    X_STATUS status = store.vfs().OpenFile(nullptr, kPath, FileDisposition::kOverwriteIf,
                                           FileAccess::kGenericWrite, false, true, &file, &action);
    if (status == X_STATUS_DELETE_PENDING) {
      continue;  // the last round's delete waits for the opener's handle
    }
    if (status != X_STATUS_SUCCESS || !file) {
      unexpected.fetch_add(1);
      continue;
    }
    file->entry()->SetForDeletion(true);
    file->Destroy();
  }
  done.store(true);
  opener.join();

  CHECK(unexpected.load() == 0);
  const bool on_host = std::filesystem::exists(store.root() / "thumb.dat");
  const bool in_tree = store.vfs().ResolvePath(kPath) != nullptr;
  CHECK(on_host == in_tree);
  CHECK_FALSE(on_host);  // every round's delete is carried out by the last close
}

TEST_CASE("VFS delete on close: a file renamed into another folder is deleted where it is",
          "[filesystem][vfs]") {
  ScopedPhotoStore store;
  rex::filesystem::File* file = store.Open("photo:\\loose.dat");
  REQUIRE(file->entry()->Rename("photo:\\PinkLambo\\moved.dat") == X_STATUS_SUCCESS);
  REQUIRE(std::filesystem::exists(store.root() / "PinkLambo" / "moved.dat"));
  file->entry()->SetForDeletion(true);
  file->Destroy();
  CHECK_FALSE(std::filesystem::exists(store.root() / "PinkLambo" / "moved.dat"));
  CHECK_FALSE(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(store.HostNames("PinkLambo").size() == 3);  // the photo's own files kept
}

TEST_CASE("VFS delete on close: a file closed after its device is gone", "[filesystem][vfs]") {
  ScopedPhotoStore store;
  rex::filesystem::File* file = store.Open("photo:\\loose.dat");
  file->entry()->SetForDeletion(true);
  REQUIRE(store.vfs().UnregisterSymbolicLink(kSymlink));
  REQUIRE(store.vfs().UnregisterDevice(kMountPath));
  // The entry is gone with its device: the close reads nothing of it and deletes nothing.
  file->Destroy();
  CHECK(std::filesystem::exists(store.root() / "loose.dat"));
}
