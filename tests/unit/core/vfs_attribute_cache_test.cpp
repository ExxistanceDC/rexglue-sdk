#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/filesystem.h>
#include <rex/filesystem/devices/host_path_device.h>
#include <rex/filesystem/entry.h>
#include <rex/filesystem/vfs.h>
#include <rex/system/util/string_utils.h>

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
  CHECK(stats.stores == 4);
  CHECK(stats.hits == 6);
  // dir\missing\deeper.bin: kept as its missing folder, dir\missing.
  CHECK(stats.folders_kept == 1);
  CHECK(stats.folder_hits == 1);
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

// ---- Missing folders -----------------------------------------------------------------------

namespace {

// A content package's shape: media\audio holds a file, media\db and the rest do not exist.
void MakePackage(const ScopedFolder& folder) {
  std::filesystem::create_directories(folder.root() / "media" / "audio");
  folder.Write("media/audio/a.bin", "AUDIO");
}

// Every path asked: the answer must be the one a plain resolve gives.
void CheckAll(VirtualFileSystem& vfs, std::initializer_list<std::string_view> paths) {
  for (std::string_view path : paths) {
    INFO(std::string(path));
    CHECK(vfs.QueryAttributes(path) == Resolved(vfs, path));
  }
}

// A host-path device that does not say it resolves by walking.
class NoWalkDevice : public HostPathDevice {
 public:
  using HostPathDevice::HostPathDevice;
  bool resolves_by_walk() const override { return false; }
};

}  // namespace

TEST_CASE("VFS missing folders answer every name under a folder the device lacks",
          "[filesystem][vfs]") {
  ScopedFolder folder("folders");
  MakePackage(folder);
  VirtualFileSystem vfs;
  Mount(vfs, folder, "\\Content\\1\\", "dlc:", false, true);  // as ContentPackage mounts

  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\patch\\1000_merge.slt").found);
  auto s = vfs.attribute_cache_stats();
  CHECK(s.folders_kept == 1);  // dlc:\media\db, the shallowest folder missing
  CHECK(s.stores == 0);
  CHECK(s.folder_hits == 0);

  // New names in the same folder, deeper ones, and another folder under it: no resolve.
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\patch\\2000_merge.slt").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\x.bin").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\other\\deeper\\y.bin").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\\\double\\z.bin").found);  // empty name
  s = vfs.attribute_cache_stats();
  CHECK(s.folder_hits == 4);
  CHECK(s.folders_kept == 1);

  // The folder itself, what exists, and a missing name in a folder that exists: resolved and
  // kept by path as before.
  CheckAll(vfs, {"dlc:\\media\\db", "dlc:\\media\\audio\\a.bin", "dlc:\\media\\audio\\b.bin",
                 "dlc:\\media", "dlc:\\media\\audio"});
  s = vfs.attribute_cache_stats();
  CHECK(s.folder_hits == 4);
  CHECK(s.folders_kept == 1);
  CHECK(s.stores == 5);

  // ".." leaves the folder: never answered by it.
  CHECK(vfs.QueryAttributes("dlc:\\media\\db\\..\\audio\\a.bin").found);
  CHECK(vfs.QueryAttributes("dlc:\\media\\db\\.\\..\\audio\\a.bin").found);
  CHECK(vfs.attribute_cache_stats().folder_hits == 4);

  // A nested path whose parent is missing keeps the shallowest missing folder.
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\cars\\POR_7\\stripe\\t.xpr").found);
  CHECK(vfs.attribute_cache_stats().folders_kept == 2);  // dlc:\media\cars
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\cars\\x.bin").found);
  CHECK(vfs.attribute_cache_stats().folder_hits == 5);

  CheckAll(vfs, {"dlc:\\media\\db\\patch\\1000_merge.slt", "dlc:\\media\\cars\\x.bin",
                 "dlc:\\media\\db\\other\\deeper\\y.bin"});
}

TEST_CASE("VFS missing folders are kept by their exact text: case variants",
          "[filesystem][vfs]") {
  ScopedFolder folder("folders_case");
  MakePackage(folder);
  VirtualFileSystem vfs;
  Mount(vfs, folder, "\\Content\\1\\", "dlc:", false, true);

  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\a.slt").found);
  // Another casing of the same folder: a separate key, resolved once and kept as well.
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\Media\\DB\\a.slt").found);
  auto s = vfs.attribute_cache_stats();
  CHECK(s.folders_kept == 2);
  CHECK(s.folder_hits == 0);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\Media\\DB\\b.slt").found);
  CHECK(vfs.attribute_cache_stats().folder_hits == 1);
  // A folder that exists, in any casing, is still found under its other spellings.
  CheckAll(vfs, {"dlc:\\MEDIA\\AUDIO\\A.BIN", "dlc:\\Media\\Audio\\a.bin", "dlc:\\media\\DB",
                 "dlc:\\MEDIA\\db\\a.slt"});
  CHECK(vfs.QueryAttributes("dlc:\\MEDIA\\AUDIO\\A.BIN").found);
}

TEST_CASE("VFS missing folders are dropped on a mount, an unmount, a link and a write",
          "[filesystem][vfs]") {
  ScopedFolder a("folders_a");
  ScopedFolder b("folders_b");
  ScopedFolder other("folders_other");
  MakePackage(a);
  VirtualFileSystem vfs;
  Mount(vfs, a, "\\Content\\1\\", "dlc:", false, true);

  // A mount: the folder made on the host meanwhile is found.
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\p1.slt").found);
  std::filesystem::create_directories(a.root() / "media" / "db");
  a.Write("media/db/p1.slt", "1");
  Mount(vfs, other, "\\Content\\9\\", "other:", true, false);
  CHECK(vfs.QueryAttributes("dlc:\\media\\db\\p1.slt").found);

  // An unmount.
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\ui\\t.xpr").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\ui\\u.xpr").found);
  CHECK(vfs.attribute_cache_stats().folder_hits == 1);
  std::filesystem::create_directories(a.root() / "media" / "ui");
  a.Write("media/ui/u.xpr", "u");
  REQUIRE(vfs.UnregisterSymbolicLink("other:"));  // a change itself
  REQUIRE(vfs.UnregisterDevice("\\Content\\9\\"));
  CHECK(vfs.QueryAttributes("dlc:\\media\\ui\\u.xpr").found);

  // A symbolic link moved to another package that holds the folder.
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\cars\\c.bin").found);
  std::filesystem::create_directories(b.root() / "media" / "cars");
  b.Write("media/cars/c.bin", "c");
  {
    auto d = std::make_unique<HostPathDevice>("\\Content\\2\\", b.root(), false, true);
    d->set_query_cacheable(true);
    REQUIRE(d->Initialize());
    REQUIRE(vfs.RegisterDevice(std::move(d)));
  }
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\cars\\c.bin").found);  // still package a
  REQUIRE(vfs.UnregisterSymbolicLink("dlc:"));
  REQUIRE(vfs.RegisterSymbolicLink("dlc:", "\\Content\\2\\"));
  CHECK(vfs.QueryAttributes("dlc:\\media\\cars\\c.bin").found);

  // A folder made through the VFS on a cacheable device, then a file in it.
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\new\\n.bin").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\new\\m.bin").found);
  const uint64_t hits = vfs.attribute_cache_stats().folder_hits;
  REQUIRE(vfs.CreatePath("dlc:\\media\\new", rex::filesystem::kFileAttributeDirectory) != nullptr);
  CHECK(vfs.QueryAttributes("dlc:\\media\\new").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\new\\n.bin").found);  // resolved: no folder hit
  CHECK(vfs.attribute_cache_stats().folder_hits == hits);
  rex::filesystem::File* file = nullptr;
  FileAction action = FileAction::kDoesNotExist;
  REQUIRE(vfs.OpenFile(nullptr, "dlc:\\media\\new\\n.bin", FileDisposition::kCreate,
                       FileAccess::kGenericWrite, false, true, &file,
                       &action) == X_STATUS_SUCCESS);
  file->Destroy();
  CHECK(vfs.QueryAttributes("dlc:\\media\\new\\n.bin").found);
  CheckAll(vfs, {"dlc:\\media\\new\\n.bin", "dlc:\\media\\cars\\c.bin", "dlc:\\media\\db\\p1.slt"});
}

TEST_CASE("VFS missing folders: no folder kept that a longer link or mount could reach",
          "[filesystem][vfs]") {
  ScopedFolder a("folders_link_a");
  ScopedFolder b("folders_link_b");
  MakePackage(a);
  b.Write("x.bin", "X");
  {
    // A link deeper than the missing folder, to another device: whichever link symlinks_ tries
    // first, every answer is the plain resolve's, and dlc:\media\db is not kept.
    VirtualFileSystem vfs;
    Mount(vfs, a, "\\Content\\1\\", "dlc:", false, true);
    Mount(vfs, b, "\\Content\\2\\", "dlc:\\media\\db\\patch", false, true);
    CheckAll(vfs, {"dlc:\\media\\db\\patch\\x.bin", "dlc:\\media\\db\\other\\y.bin",
                   "dlc:\\media\\db\\patch\\x.bin", "dlc:\\media\\db\\other\\z.bin"});
    CHECK(vfs.attribute_cache_stats().folders_kept == 0);
    CHECK(vfs.attribute_cache_stats().folder_hits == 0);
  }
  {
    // A mount path deeper than the missing folder, earlier in the device order: a path under
    // the folder can reach that device, so the folder is not kept.
    VirtualFileSystem vfs;
    auto deep = std::make_unique<HostPathDevice>("\\Content\\1\\media\\db\\patch", b.root(),
                                                 false, true);
    deep->set_query_cacheable(true);
    REQUIRE(deep->Initialize());
    REQUIRE(vfs.RegisterDevice(std::move(deep)));
    Mount(vfs, a, "\\Content\\1", "dlc:", false, true);
    CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\other\\y.bin").found);
    CHECK(vfs.QueryAttributes("dlc:\\media\\db\\patch\\x.bin").found);
    CheckAll(vfs, {"dlc:\\media\\db\\other\\y.bin", "dlc:\\media\\db\\patch\\x.bin"});
    CHECK(vfs.attribute_cache_stats().folders_kept == 0);
  }
}

TEST_CASE("VFS missing folders: none kept on a writable, a non-walking device or when off",
          "[filesystem][vfs]") {
  ScopedFolder folder("folders_none");
  MakePackage(folder);
  {
    VirtualFileSystem vfs;
    Mount(vfs, folder, "\\Save", "save:", false, false);
    CHECK_FALSE(vfs.QueryAttributes("save:\\media\\db\\a.bin").found);
    std::filesystem::create_directories(folder.root() / "media" / "db");
    folder.Write("media/db/a.bin", "x");  // a host-side write, as a save device may see
    CHECK(vfs.QueryAttributes("save:\\media\\db\\a.bin").found);
    CHECK(vfs.attribute_cache_stats().folders_kept == 0);
    std::filesystem::remove_all(folder.root() / "media" / "db");
  }
  {
    VirtualFileSystem vfs;
    auto d = std::make_unique<NoWalkDevice>("\\Content\\1\\", folder.root(), true, true);
    REQUIRE(d->Initialize());
    REQUIRE(vfs.RegisterDevice(std::move(d)));
    REQUIRE(vfs.RegisterSymbolicLink("dlc:", "\\Content\\1\\"));
    CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\a.bin").found);
    CHECK(vfs.attribute_cache_stats().folders_kept == 0);
    CHECK(vfs.attribute_cache_stats().stores == 1);
  }
  {
    VirtualFileSystem vfs;
    Mount(vfs, folder, "\\Content\\1\\", "dlc:", true, false);
    vfs.set_missing_folder_cache(false);
    CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\a.bin").found);
    CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\b.bin").found);
    const auto s = vfs.attribute_cache_stats();
    CHECK(s.folders_kept == 0);
    CHECK(s.stores == 2);
  }
}

TEST_CASE("VFS missing folders: verify mode checks every path under a kept folder",
          "[filesystem][vfs]") {
  ScopedFolder folder("folders_verify");
  MakePackage(folder);
  VirtualFileSystem vfs;
  Mount(vfs, folder, "\\Content\\1\\", "dlc:", false, true);
  vfs.set_attribute_cache_mode(AttributeCacheMode::kVerify);  // the device-wide mode too

  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\a.slt").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\b.slt").found);
  CHECK_FALSE(vfs.QueryAttributes("dlc:\\media\\db\\patch\\c.slt").found);
  auto s = vfs.attribute_cache_stats();
  CHECK(s.folders_kept == 1);
  CHECK(s.folder_hits == 0);
  CHECK(s.folder_verified == 2);
  CHECK(s.folder_mismatches == 0);

  // Behind the VFS (no change counted): verify resolves, finds it, and says so.
  std::filesystem::create_directories(folder.root() / "media" / "db");
  folder.Write("media/db/d.slt", "d");
  CHECK(vfs.QueryAttributes("dlc:\\media\\db\\d.slt").found);
  s = vfs.attribute_cache_stats();
  CHECK(s.folder_verified == 3);
  CHECK(s.folder_mismatches == 1);
  vfs.set_attribute_cache_mode(AttributeCacheMode::kOn);
}

// ---- The kept folders' set and the path text (the track select's layout list, ~4,100 asks a step) ----

TEST_CASE("VFS FolderSet keeps exact texts, found by a hash extended along the path",
          "[filesystem][vfs]") {
  using FolderSet = VirtualFileSystem::FolderSet;
  // The hash of a path's folder extended by the rest is the hash of the longer text.
  const std::string_view path = "DLCRoot3:\\media\\dlczips\\0001_pri_65\\Media\\UI\\x.xds";
  uint64_t h = FolderSet::kBasis;
  size_t done = 0;
  for (size_t pos = path.find('\\', 1); pos != std::string_view::npos; pos = path.find('\\', pos + 1)) {
    h = FolderSet::Extend(h, path.substr(done, pos - done));
    done = pos;
    CHECK(h == FolderSet::Hash(path.substr(0, pos)));
  }
  FolderSet set;
  CHECK(set.empty());
  CHECK(set.Insert("dlc:\\media\\db"));
  CHECK_FALSE(set.Insert("dlc:\\media\\db"));  // already kept
  CHECK(set.Insert("dlc:\\Media\\DB"));         // another spelling: its own text
  CHECK(set.size() == 2);
  CHECK(set.Contains(FolderSet::Hash("dlc:\\media\\db"), "dlc:\\media\\db"));
  CHECK_FALSE(set.Contains(FolderSet::Hash("dlc:\\media\\dB"), "dlc:\\media\\dB"));
  // A hash given with another text never matches it (the texts are compared).
  CHECK_FALSE(set.Contains(FolderSet::Hash("dlc:\\media\\db"), "dlc:\\media\\dc"));
  CHECK(set.Erase("dlc:\\media\\db"));
  CHECK_FALSE(set.Erase("dlc:\\media\\db"));
  CHECK_FALSE(set.Contains(FolderSet::Hash("dlc:\\media\\db"), "dlc:\\media\\db"));
  CHECK(set.size() == 1);
  set.clear();
  CHECK(set.empty());
  CHECK_FALSE(set.Contains(FolderSet::Hash("dlc:\\Media\\DB"), "dlc:\\Media\\DB"));
}

TEST_CASE("VFS missing folders of many packages answer as a resolve does", "[filesystem][vfs]") {
  // ~210 content packages, each asked for a picture under a folder it lacks, as the track select
  // asks: every answer the plain resolve's, each package's folder kept once and hit after.
  constexpr int kPackages = 210;
  std::vector<std::unique_ptr<ScopedFolder>> folders;
  VirtualFileSystem vfs;
  for (int i = 0; i < kPackages; ++i) {
    folders.push_back(std::make_unique<ScopedFolder>("pkgs"));
    MakePackage(*folders.back());
    Mount(vfs, *folders.back(), "\\Content\\" + std::to_string(i + 1) + "\\",
          "DLCRoot" + std::to_string(i) + ":", false, true);
  }
  auto picture = [](int i, int n) {
    return "DLCRoot" + std::to_string(i) +
           ":\\media\\ui\\textures\\ui4\\logos\\mini_track_ribbons\\rib_sidewinder" +
           std::to_string(n) + ".xds";
  };
  for (int n = 1; n <= 3; ++n) {
    for (int i = 0; i < kPackages; ++i) {
      const std::string path = picture(i, n);
      INFO(path);
      CHECK_FALSE(vfs.QueryAttributes(path).found);
      CHECK(vfs.QueryAttributes(path) == Resolved(vfs, path));
    }
  }
  const auto s = vfs.attribute_cache_stats();
  CHECK(s.folders_kept == kPackages);              // DLCRoot<i>:\media\ui, once each
  CHECK(s.folder_hits == kPackages * (3 * 2 - 1));  // every ask after the first of each package
  // What exists is still found, in every package.
  for (int i = 0; i < kPackages; i += 37) {
    CheckAll(vfs, {"DLCRoot" + std::to_string(i) + ":\\media\\audio\\a.bin"});
    CHECK(vfs.QueryAttributes("DLCRoot" + std::to_string(i) + ":\\media\\audio\\a.bin").found);
  }
}

TEST_CASE("TrimmedPathInto gives TranslateAnsiPath's text without a heap string", "[filesystem]") {
  char buffer[16];
  std::string overflow;
  for (std::string_view raw :
       {"", " ", "\t\r\n ", "game:\\a.bin", "  game:\\a.bin\t", "game:\\a b.bin", " x ",
        "0123456789abcdef", " 0123456789abcde", "0123456789abcdefg", "  0123456789abcdefgh  "}) {
    INFO(std::string(raw));
    overflow.clear();
    const std::string_view got = rex::system::util::TrimmedPathInto(raw, buffer, overflow);
    CHECK(got == rex::string::trim_string(raw));
    // Held by the buffer when the untrimmed text fits it, else by the overflow string.
    if (raw.size() <= sizeof(buffer)) {
      CHECK(overflow.empty());
    } else {
      CHECK(got.data() >= overflow.data());
    }
  }
}