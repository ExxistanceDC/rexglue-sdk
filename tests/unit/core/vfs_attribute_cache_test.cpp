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
  vfs.set_attribute_cache_mode(AttributeCacheMode::kOn);  // the device-wide mode too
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

namespace {
// The process-wide missing-name mode, back to its default when a test ends.
struct MissingNameModeScope {
  explicit MissingNameModeScope(AttributeCacheMode mode) {
    HostPathDevice::set_missing_name_mode(mode);
  }
  ~MissingNameModeScope() { HostPathDevice::set_missing_name_mode(AttributeCacheMode::kOn); }
};
}  // namespace

TEST_CASE("HostPathDevice answers a name found missing again without the host",
          "[filesystem][vfs]") {
  ScopedFolder folder("missing");
  VirtualFileSystem vfs;
  MissingNameModeScope scope(AttributeCacheMode::kOn);
  Mount(vfs, folder, "\\Content", "dlc:", false, true);
  const auto before = HostPathDevice::missing_name_stats();

  CHECK(vfs.ResolvePath("dlc:\\dir\\media\\db\\patch\\1000_merge.slt") == nullptr);
  CHECK(vfs.ResolvePath("dlc:\\dir\\media\\db\\patch\\2000_merge.slt") == nullptr);
  CHECK(vfs.ResolvePath("dlc:\\DIR\\MEDIA\\x.bin") == nullptr);  // any casing
  CHECK(vfs.ResolvePath("dlc:\\dir\\other.bin") == nullptr);     // another name: asked
  CHECK(vfs.ResolvePath("dlc:\\file.bin") != nullptr);           // what exists, as ever
  CHECK(vfs.ResolvePath("dlc:\\dir") != nullptr);
  const auto s = HostPathDevice::missing_name_stats();
  CHECK(s.kept - before.kept == 2);          // dir\media, dir\other.bin
  CHECK(s.answered - before.answered == 2);  // the second patch, the upper-case path

  // A change anywhere drops the names kept: a folder made since is found.
  std::filesystem::create_directories(folder.root() / "dir" / "media");
  rex::filesystem::NoteContentChange();
  CHECK(vfs.ResolvePath("dlc:\\dir\\media") != nullptr);
  CHECK(vfs.ResolvePath("dlc:\\dir\\media\\db") == nullptr);
}

TEST_CASE("HostPathDevice keeps no missing name on a device that is not cacheable",
          "[filesystem][vfs]") {
  ScopedFolder folder("missing_rw");
  VirtualFileSystem vfs;
  MissingNameModeScope scope(AttributeCacheMode::kOn);
  Mount(vfs, folder, "\\Save", "save:", false, false);
  const auto before = HostPathDevice::missing_name_stats();
  CHECK(vfs.ResolvePath("save:\\dir\\new.bin") == nullptr);
  folder.Write("dir/new.bin", "x");  // a host-side write, as a save device may see
  CHECK(vfs.ResolvePath("save:\\dir\\new.bin") != nullptr);
  CHECK(HostPathDevice::missing_name_stats().kept == before.kept);
}

TEST_CASE("HostPathDevice missing names: off asks the host each time, verify compares",
          "[filesystem][vfs]") {
  ScopedFolder folder("missing_modes");
  VirtualFileSystem vfs;
  Mount(vfs, folder, "\\Content", "dlc:", false, true);
  {
    vfs.set_attribute_cache_mode(AttributeCacheMode::kOff);  // sets the device mode too
    MissingNameModeScope scope(AttributeCacheMode::kOff);
    CHECK(HostPathDevice::missing_name_mode() == AttributeCacheMode::kOff);
    const auto before = HostPathDevice::missing_name_stats();
    CHECK(vfs.ResolvePath("dlc:\\dir\\late.bin") == nullptr);
    folder.Write("dir/late.bin", "x");  // behind the VFS: seen, with nothing kept
    CHECK(vfs.ResolvePath("dlc:\\dir\\late.bin") != nullptr);
    CHECK(HostPathDevice::missing_name_stats().kept == before.kept);
  }
  {
    MissingNameModeScope scope(AttributeCacheMode::kVerify);
    const auto before = HostPathDevice::missing_name_stats();
    CHECK(vfs.ResolvePath("dlc:\\dir\\later.bin") == nullptr);
    CHECK(vfs.ResolvePath("dlc:\\dir\\later.bin") == nullptr);  // resolved and compared
    folder.Write("dir/later.bin", "x");  // behind the VFS: verify still finds it, and says so
    CHECK(vfs.ResolvePath("dlc:\\dir\\later.bin") != nullptr);
    const auto s = HostPathDevice::missing_name_stats();
    CHECK(s.answered == before.answered);
    CHECK(s.verified - before.verified == 2);
    CHECK(s.mismatches - before.mismatches == 1);
  }
  vfs.set_attribute_cache_mode(AttributeCacheMode::kOn);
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
