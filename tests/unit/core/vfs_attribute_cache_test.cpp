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
using rex::filesystem::AttributeCacheMode;
using rex::filesystem::FileAccess;
using rex::filesystem::FileAction;
using rex::filesystem::FileDisposition;
using rex::filesystem::HostPathDevice;
using rex::filesystem::PathAttributes;
using rex::filesystem::VirtualFileSystem;

namespace {

class ScopedFolder {
 public:
  explicit ScopedFolder(std::string_view name) {
    root_ = std::filesystem::temp_directory_path() /
            ("rexglue_vfs_attr_" + std::string(name) + "_" + std::to_string(counter_++));
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
    std::filesystem::create_directories(root_ / "dir", ec);
    Write("file.bin", "ABCDEFGH");
  }
  ~ScopedFolder() {
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
  }
  void Write(std::string_view name, std::string_view text) const {
    FILE* file = rex::filesystem::OpenFile(root_ / name, "wb");
    REQUIRE(file != nullptr);
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
  }
  const std::filesystem::path& root() const { return root_; }

 private:
  static int counter_;
  std::filesystem::path root_;
};

int ScopedFolder::counter_ = 0;

void Mount(VirtualFileSystem& vfs, const ScopedFolder& folder, std::string_view device,
           std::string_view link, bool read_only, bool cacheable) {
  auto d = std::make_unique<HostPathDevice>(device, folder.root(), read_only, true);
  d->set_query_cacheable(cacheable);
  REQUIRE(d->Initialize());
  REQUIRE(vfs.RegisterDevice(std::move(d)));
  REQUIRE(vfs.RegisterSymbolicLink(link, device));
}

PathAttributes Resolved(VirtualFileSystem& vfs, std::string_view path) {
  PathAttributes a;
  if (auto* entry = vfs.ResolvePath(path)) {
    a.create_timestamp = entry->create_timestamp();
    a.access_timestamp = entry->access_timestamp();
    a.write_timestamp = entry->write_timestamp();
    a.allocation_size = entry->allocation_size();
    a.size = entry->size();
    a.attributes = entry->attributes();
    a.found = true;
  }
  return a;
}

}  // namespace

TEST_CASE("VFS attribute cache answers as ResolvePath does on a read-only device",
          "[filesystem][vfs]") {
  ScopedFolder folder("ro");
  VirtualFileSystem vfs;
  Mount(vfs, folder, "\\Disc", "disc:", true, false);

  for (std::string_view path : {"disc:\\file.bin", "disc:\\FILE.BIN", "disc:\\dir",
                                "disc:\\missing.bin", "disc:\\dir\\missing\\deeper.bin"}) {
    const PathAttributes first = vfs.QueryAttributes(path);
    const PathAttributes second = vfs.QueryAttributes(path);
    CHECK(first == Resolved(vfs, path));
    CHECK(second == first);
  }
  CHECK(vfs.QueryAttributes("disc:\\file.bin").size == 8);
  CHECK_FALSE(vfs.QueryAttributes("disc:\\missing.bin").found);
  const auto stats = vfs.attribute_cache_stats();
  CHECK(stats.stores == 5);
  CHECK(stats.hits == 7);
}

TEST_CASE("VFS attribute cache verify mode compares every kept answer", "[filesystem][vfs]") {
  ScopedFolder folder("verify");
  VirtualFileSystem vfs;
  Mount(vfs, folder, "\\Disc", "disc:", true, false);
  vfs.set_attribute_cache_mode(AttributeCacheMode::kVerify);
  vfs.QueryAttributes("disc:\\file.bin");
  vfs.QueryAttributes("disc:\\file.bin");
  vfs.QueryAttributes("disc:\\missing.bin");
  vfs.QueryAttributes("disc:\\missing.bin");
  const auto stats = vfs.attribute_cache_stats();
  CHECK(stats.hits == 0);
  CHECK(stats.verified == 2);
  CHECK(stats.mismatches == 0);
}

TEST_CASE("VFS attribute cache keeps nothing for a writable device", "[filesystem][vfs]") {
  ScopedFolder folder("rw");
  VirtualFileSystem vfs;
  Mount(vfs, folder, "\\Save", "save:", false, false);
  vfs.QueryAttributes("save:\\missing.bin");
  folder.Write("missing.bin", "x");  // a host-side write, as a writable device may see
  CHECK(vfs.QueryAttributes("save:\\missing.bin").found);
  CHECK(vfs.attribute_cache_stats().stores == 0);
}

TEST_CASE("VFS attribute cache drops its answers on a change through the VFS",
          "[filesystem][vfs]") {
  ScopedFolder folder("content");
  VirtualFileSystem vfs;
  // A content package: writable underneath, marked cacheable by its owner.
  Mount(vfs, folder, "\\Content", "dlc:", false, true);

  CHECK_FALSE(vfs.QueryAttributes("dlc:\\new.bin").found);
  rex::filesystem::File* file = nullptr;
  FileAction action = FileAction::kDoesNotExist;
  REQUIRE(vfs.OpenFile(nullptr, "dlc:\\new.bin", FileDisposition::kCreate,
                       FileAccess::kGenericWrite, false, true, &file,
                       &action) == X_STATUS_SUCCESS);
  CHECK(vfs.QueryAttributes("dlc:\\new.bin").found);

  const uint64_t before = rex::filesystem::ContentGeneration();
  const std::array<uint8_t, 3> payload{'a', 'b', 'c'};
  size_t written = 0;
  REQUIRE(file->WriteSync(std::span<const uint8_t>(payload), 0, &written) == X_STATUS_SUCCESS);
  CHECK(rex::filesystem::ContentGeneration() != before);
  file->Destroy();

  REQUIRE(vfs.DeletePath("dlc:\\new.bin"));
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\new.bin").found);
  CHECK(vfs.QueryAttributes("dlc:\\new.bin") == Resolved(vfs, "dlc:\\new.bin"));
}

TEST_CASE("VFS attribute cache drops its answers on a mount", "[filesystem][vfs]") {
  ScopedFolder disc("disc");
  ScopedFolder dlc("dlc");
  VirtualFileSystem vfs;
  Mount(vfs, disc, "\\Disc", "disc:", true, false);
  CHECK(vfs.QueryAttributes("disc:\\file.bin").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\file.bin").found);  // no device: never kept
  Mount(vfs, dlc, "\\Dlc", "dlc:", true, false);
  CHECK(vfs.QueryAttributes("dlc:\\file.bin").found);
  REQUIRE(vfs.UnregisterSymbolicLink("dlc:"));
  REQUIRE(vfs.UnregisterDevice("\\Dlc"));
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\file.bin").found);
  CHECK(vfs.attribute_cache_stats().flushes >= 2);
}
