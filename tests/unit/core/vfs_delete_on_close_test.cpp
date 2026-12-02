// NT delete on close through the VFS: an entry set for deletion (FileDispositionInformation,
// FILE_DELETE_ON_CLOSE) goes when the last File open on it is destroyed.
//
// The case that found it: Forza Motorsport 4 saves a photo as a folder (photo:\<name>\) holding
// image@<capture time>User, metadata and thumb. Saving over a name, or deleting a photo, deletes
// the old files and the folder (open, set for deletion, close - the guest's DeleteFile and
// RemoveDirectory). With the deletion never carried out, the old image stayed beside the new one
// and the game, which takes a folder's picture by the name "image*", showed it as corrupted.

#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/vfs.h>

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
