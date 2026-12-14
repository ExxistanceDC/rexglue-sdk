#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/vfs.h>

using rex::X_STATUS;
using rex::filesystem::FileAccess;
using rex::filesystem::FileAction;
using rex::filesystem::FileDisposition;
using rex::filesystem::HostPathDevice;
using rex::filesystem::VirtualFileSystem;

namespace {

constexpr std::string_view kMountPath = "\\TestStore";
constexpr std::string_view kSymlink = "test:";
constexpr std::string_view kGuestPath = "test:\\savegame.dat";
constexpr std::string_view kOriginal = "AAAA";

class ScopedStore {
 public:
  ScopedStore() {
    root_ = std::filesystem::temp_directory_path() /
            ("rexglue_vfs_overwrite_" + std::to_string(counter_++));
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
    std::filesystem::create_directories(root_, ec);

    FILE* file = rex::filesystem::OpenFile(host_path(), "wb");
    REQUIRE(file != nullptr);
    fwrite(kOriginal.data(), 1, kOriginal.size(), file);
    fclose(file);

    auto device = std::make_unique<HostPathDevice>(kMountPath, root_, false, true);
    REQUIRE(device->Initialize());
    REQUIRE(vfs_.RegisterDevice(std::move(device)));
    REQUIRE(vfs_.RegisterSymbolicLink(kSymlink, kMountPath));
  }

  ~ScopedStore() {
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
  }

  VirtualFileSystem& vfs() { return vfs_; }

  std::filesystem::path host_path() const { return root_ / "savegame.dat"; }

 private:
  static int counter_;
  std::filesystem::path root_;
  VirtualFileSystem vfs_;
};

int ScopedStore::counter_ = 0;

}  // namespace

TEST_CASE("VFS overwrite truncates in place instead of deleting", "[filesystem][vfs]") {
  ScopedStore store;

  rex::filesystem::File* reader = nullptr;
  FileAction action = FileAction::kDoesNotExist;
  REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kOpen,
                               FileAccess::kGenericRead, false, true, &reader,
                               &action) == X_STATUS_SUCCESS);
  REQUIRE(reader != nullptr);
  CHECK(action == FileAction::kOpened);

  rex::filesystem::File* writer = nullptr;
  REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kOverwriteIf,
                               FileAccess::kGenericWrite, false, true, &writer,
                               &action) == X_STATUS_SUCCESS);
  REQUIRE(writer != nullptr);
  CHECK(action == FileAction::kOverwritten);
  CHECK(std::filesystem::file_size(store.host_path()) == 0);

  const std::array<uint8_t, 1> payload{'B'};
  size_t written = 0;
  REQUIRE(writer->WriteSync(std::span<const uint8_t>(payload), 0, &written) == X_STATUS_SUCCESS);
  CHECK(written == payload.size());

  std::array<uint8_t, 8> buffer{};
  size_t read = 0;
  CHECK(reader->ReadSync(std::span<uint8_t>(buffer), 0, &read) == X_STATUS_SUCCESS);
  CHECK(read == payload.size());
  CHECK(buffer[0] == 'B');

  writer->Destroy();
  reader->Destroy();

  CHECK(std::filesystem::exists(store.host_path()));
  CHECK(std::filesystem::file_size(store.host_path()) == payload.size());
}

TEST_CASE("VFS overwrite of a file held open by a reader keeps the file", "[filesystem][vfs]") {
  ScopedStore store;

  rex::filesystem::File* reader = nullptr;
  FileAction action = FileAction::kDoesNotExist;
  REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kOpen,
                               FileAccess::kGenericRead, false, true, &reader,
                               &action) == X_STATUS_SUCCESS);

  rex::filesystem::File* writer = nullptr;
  REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kSuperscede,
                               FileAccess::kGenericWrite, false, true, &writer,
                               &action) == X_STATUS_SUCCESS);
  CHECK(action == FileAction::kSuperseded);

  writer->Destroy();
  reader->Destroy();

  CHECK(std::filesystem::exists(store.host_path()));
}

// A file removed on the host behind the VFS (by another program, or by the host side of the
// runtime) leaves its entry in the tree. The next open finds the host file gone and drops the
// entry; it must then make the file anew. The case that found it: Forza Motorsport 4's BigShot
// writes CACHE:\ForzaBigshot.bmp (CreateFile, CREATE_ALWAYS = kOverwriteIf), the port turns it
// into a PNG and removes the BMP on the host; the second BigShot's create was refused (0xC0000022)
// because the old entry stayed and CreateEntry took the name as taken.
TEST_CASE("VFS makes again a file removed on the host behind its back", "[filesystem][vfs]") {
  ScopedStore store;
  for (int round = 0; round < 3; ++round) {
    INFO("round " << round);
    REQUIRE(std::filesystem::remove(store.host_path()));

    rex::filesystem::File* writer = nullptr;
    FileAction action = FileAction::kDoesNotExist;
    REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kOverwriteIf,
                                 FileAccess::kGenericWrite, false, true, &writer,
                                 &action) == X_STATUS_SUCCESS);
    REQUIRE(writer != nullptr);
    CHECK(action == FileAction::kCreated);
    const std::array<uint8_t, 2> payload{'C', uint8_t('0' + round)};
    size_t written = 0;
    REQUIRE(writer->WriteSync(std::span<const uint8_t>(payload), 0, &written) == X_STATUS_SUCCESS);
    writer->Destroy();
    CHECK(std::filesystem::file_size(store.host_path()) == payload.size());
  }
}

TEST_CASE("VFS makes again a file removed on the host while a File holds it", "[filesystem][vfs]") {
  ScopedStore store;
  rex::filesystem::File* reader = nullptr;
  FileAction action = FileAction::kDoesNotExist;
  REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kOpen,
                               FileAccess::kGenericRead, false, true, &reader,
                               &action) == X_STATUS_SUCCESS);
  // The device shares delete, so the host removes the name at once (POSIX semantics on Windows).
  REQUIRE(std::filesystem::remove(store.host_path()));

  rex::filesystem::File* writer = nullptr;
  REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kOverwriteIf,
                               FileAccess::kGenericWrite, false, true, &writer,
                               &action) == X_STATUS_SUCCESS);
  const std::array<uint8_t, 1> payload{'N'};
  size_t written = 0;
  REQUIRE(writer->WriteSync(std::span<const uint8_t>(payload), 0, &written) == X_STATUS_SUCCESS);
  // The reader still reads the file it opened, not the new one.
  std::array<uint8_t, 8> buffer{};
  size_t read = 0;
  CHECK(reader->ReadSync(std::span<uint8_t>(buffer), 0, &read) == X_STATUS_SUCCESS);
  CHECK(read == kOriginal.size());
  reader->Destroy();
  writer->Destroy();
  CHECK(std::filesystem::file_size(store.host_path()) == payload.size());
}

TEST_CASE("VFS open of a file removed on the host fails, then a create succeeds",
          "[filesystem][vfs]") {
  ScopedStore store;
  REQUIRE(std::filesystem::remove(store.host_path()));

  rex::filesystem::File* file = nullptr;
  FileAction action = FileAction::kOpened;
  CHECK(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kOpen, FileAccess::kGenericRead,
                             false, true, &file, &action) == X_STATUS_NO_SUCH_FILE);
  CHECK(action == FileAction::kDoesNotExist);
  CHECK(store.vfs().ResolvePath(kGuestPath) == nullptr);

  REQUIRE(store.vfs().OpenFile(nullptr, kGuestPath, FileDisposition::kCreate,
                               FileAccess::kGenericWrite, false, true, &file,
                               &action) == X_STATUS_SUCCESS);
  CHECK(action == FileAction::kCreated);
  file->Destroy();
  CHECK(std::filesystem::exists(store.host_path()));
}

TEST_CASE("VFS makes again a directory removed on the host behind its back", "[filesystem][vfs]") {
  ScopedStore store;
  constexpr std::string_view kFolder = "test:\\folder";
  const auto host_folder = store.host_path().parent_path() / "folder";

  rex::filesystem::File* dir = nullptr;
  FileAction action = FileAction::kDoesNotExist;
  REQUIRE(store.vfs().OpenFile(nullptr, kFolder, FileDisposition::kCreate, FileAccess::kGenericRead,
                               true, false, &dir, &action) == X_STATUS_SUCCESS);
  dir->Destroy();
  REQUIRE(std::filesystem::is_directory(host_folder));
  REQUIRE(std::filesystem::remove(host_folder));

  REQUIRE(store.vfs().OpenFile(nullptr, kFolder, FileDisposition::kCreate, FileAccess::kGenericRead,
                               true, false, &dir, &action) == X_STATUS_SUCCESS);
  CHECK(action == FileAction::kCreated);
  dir->Destroy();
  CHECK(std::filesystem::is_directory(host_folder));
}
