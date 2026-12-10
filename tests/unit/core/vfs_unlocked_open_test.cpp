// VirtualFileSystem::OpenFile with the host file's open outside the global critical region.
//
// The case that found it: Forza Motorsport 4's audio thread opens the next race song (a 3-10 MB
// stream) when one ends. A first open of a file the antivirus has not scanned yet took 4 ms
// typically and up to 165 ms on a test PC, and the whole open ran under the global critical region,
// which the GPU command thread, the audio worker and the kernel take many times a frame: one frame
// came late at each song change. Now an existing file opened as it is (kOpen, kOpenIf) is pinned
// under the region (Entry::PinOpen), its host file opened without it, and its File made under it
// again.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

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
using rex::filesystem::OpenFileEvent;
using rex::filesystem::VirtualFileSystem;

namespace {

constexpr std::string_view kMountPath = "\\Store";
constexpr std::string_view kSymlink = "store:";
using Clock = std::chrono::steady_clock;

double Ms(Clock::duration d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

class ScopedStore {
 public:
  ScopedStore() {
    root_ = std::filesystem::temp_directory_path() /
            ("rexglue_vfs_unlocked_open_" + std::to_string(counter_++));
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
    std::filesystem::create_directories(root_ / "music", ec);
    WriteHost("music/song.xma", "song data");
    WriteHost("loose.dat", "AAAA");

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
  const std::filesystem::path& root() const { return root_; }

  void WriteHost(std::string_view relative, std::string_view text) {
    FILE* file = rex::filesystem::OpenFile(root_ / relative, "wb");
    REQUIRE(file != nullptr);
    fwrite(text.data(), 1, text.size(), file);
    fclose(file);
  }

  X_STATUS Open(std::string_view path, rex::filesystem::File** out,
                FileDisposition disposition = FileDisposition::kOpen,
                uint32_t access = FileAccess::kGenericRead) {
    *out = nullptr;
    FileAction action = FileAction::kDoesNotExist;
    return vfs_.OpenFile(nullptr, path, disposition, access, false, true, out, &action);
  }

  std::string Read(rex::filesystem::File* file) {
    std::string text(64, '\0');
    size_t read = 0;
    if (file->ReadSync(std::span<uint8_t>(reinterpret_cast<uint8_t*>(text.data()), text.size()),
                       0, &read) != X_STATUS_SUCCESS) {
      return {};
    }
    text.resize(read);
    return text;
  }

 private:
  static int counter_;
  std::filesystem::path root_;
  VirtualFileSystem vfs_;
};

int ScopedStore::counter_ = 0;

}  // namespace

TEST_CASE("VFS unlocked open: a slow host open does not hold the global critical region",
          "[filesystem][vfs]") {
  ScopedStore store;
  constexpr auto kSlow = std::chrono::milliseconds(200);
  std::atomic<bool> in_host_open{false};
  store.vfs().set_before_unlocked_host_open([&](std::string_view) {
    in_host_open.store(true);
    std::this_thread::sleep_for(kSlow);
  });
  OpenFileEvent seen;
  store.vfs().set_open_observer([&](const OpenFileEvent& e) { seen = e; });

  rex::filesystem::File* file = nullptr;
  X_STATUS status = X_STATUS_UNSUCCESSFUL;
  std::thread opener([&] { status = store.Open("store:\\music\\song.xma", &file); });
  while (!in_host_open.load()) {
    std::this_thread::yield();
  }
  // Another thread takes the region while the open is in its host part, as the GPU command
  // thread does several times a frame.
  const auto before = Clock::now();
  { auto global_lock = rex::thread::global_critical_region::AcquireDirect(); }
  const double waited_ms = Ms(Clock::now() - before);
  opener.join();
  std::printf("VFS unlocked open: the region taken in %.3f ms during a %lld ms host open\n",
              waited_ms, static_cast<long long>(kSlow.count()));

  CHECK(waited_ms < 50.0);
  REQUIRE(status == X_STATUS_SUCCESS);
  REQUIRE(file != nullptr);
  CHECK(store.Read(file) == "song data");
  CHECK(file->entry()->open_files() == 1);
  CHECK(seen.status == X_STATUS_SUCCESS);
  CHECK(seen.host_open_unlocked);
  CHECK(seen.host_open_ns >= uint64_t(150) * 1000000);
  CHECK(seen.elapsed_ns >= seen.host_open_ns);
  file->Destroy();
}

TEST_CASE("VFS unlocked open: a delete set during the host open waits for it", "[filesystem][vfs]") {
  ScopedStore store;
  rex::filesystem::File* deleter = nullptr;
  REQUIRE(store.Open("store:\\loose.dat", &deleter) == X_STATUS_SUCCESS);

  std::atomic<bool> in_host_open{false}, go_on{false};
  const auto opener_id = std::make_shared<std::atomic<std::thread::id>>();
  store.vfs().set_before_unlocked_host_open([&](std::string_view) {
    if (std::this_thread::get_id() != opener_id->load()) return;
    in_host_open.store(true);
    while (!go_on.load()) std::this_thread::yield();
  });
  rex::filesystem::File* late = nullptr;
  X_STATUS status = X_STATUS_UNSUCCESSFUL;
  std::thread opener([&] {
    opener_id->store(std::this_thread::get_id());
    status = store.Open("store:\\loose.dat", &late);
  });
  while (!in_host_open.load()) std::this_thread::yield();

  // The other handle's guest DeleteFile: set for deletion, closed. The open in progress counts:
  // the entry and the host file stay.
  deleter->entry()->SetForDeletion(true);
  deleter->Destroy();
  CHECK(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(store.vfs().ResolvePath("store:\\loose.dat") != nullptr);
  go_on.store(true);
  opener.join();

  REQUIRE(status == X_STATUS_SUCCESS);
  REQUIRE(late != nullptr);
  CHECK(late->entry()->open_files() == 1);
  CHECK(store.Read(late) == "AAAA");
  // Its close is now the last: the delete is carried out.
  late->Destroy();
  CHECK_FALSE(std::filesystem::exists(store.root() / "loose.dat"));
  CHECK(store.vfs().ResolvePath("store:\\loose.dat") == nullptr);
}

TEST_CASE("VFS unlocked open: an entry deleted by path during the host open is not opened",
          "[filesystem][vfs]") {
  ScopedStore store;
  std::atomic<bool> in_host_open{false}, go_on{false};
  store.vfs().set_before_unlocked_host_open([&](std::string_view) {
    in_host_open.store(true);
    while (!go_on.load()) std::this_thread::yield();
  });
  rex::filesystem::File* file = nullptr;
  X_STATUS status = X_STATUS_UNSUCCESSFUL;
  std::thread opener([&] { status = store.Open("store:\\loose.dat", &file); });
  while (!in_host_open.load()) std::this_thread::yield();
  // The entry goes (and with it the pinned state's pointer); the open must not make a File on it.
  REQUIRE(store.vfs().DeletePath("store:\\loose.dat"));
  go_on.store(true);
  opener.join();
  CHECK(status == X_STATUS_NO_SUCH_FILE);
  CHECK(file == nullptr);
  CHECK(store.vfs().ResolvePath("store:\\loose.dat") == nullptr);
}

TEST_CASE("VFS unlocked open: a device unmounted during the host open", "[filesystem][vfs]") {
  ScopedStore store;
  std::atomic<bool> in_host_open{false}, go_on{false};
  store.vfs().set_before_unlocked_host_open([&](std::string_view) {
    in_host_open.store(true);
    while (!go_on.load()) std::this_thread::yield();
  });
  rex::filesystem::File* file = nullptr;
  X_STATUS status = X_STATUS_UNSUCCESSFUL;
  std::thread opener([&] { status = store.Open("store:\\music\\song.xma", &file); });
  while (!in_host_open.load()) std::this_thread::yield();
  REQUIRE(store.vfs().UnregisterSymbolicLink(kSymlink));
  REQUIRE(store.vfs().UnregisterDevice(kMountPath));
  go_on.store(true);
  opener.join();
  CHECK(status != X_STATUS_SUCCESS);
  CHECK(file == nullptr);
  // The host file is untouched.
  CHECK(std::filesystem::exists(store.root() / "music" / "song.xma"));
}

TEST_CASE("VFS unlocked open: a file gone from the host is answered by the locked open",
          "[filesystem][vfs]") {
  ScopedStore store;
  std::filesystem::remove(store.root() / "loose.dat");
  OpenFileEvent seen;
  store.vfs().set_open_observer([&](const OpenFileEvent& e) { seen = e; });
  rex::filesystem::File* file = nullptr;
  CHECK(store.Open("store:\\loose.dat", &file) == X_STATUS_NO_SUCH_FILE);
  CHECK(file == nullptr);
  CHECK_FALSE(seen.host_open_unlocked);  // the host open failed: done again under the region
  CHECK(seen.status == X_STATUS_NO_SUCH_FILE);
}

TEST_CASE("VFS unlocked open: opens, writes, deletes and the region on many threads",
          "[filesystem][vfs]") {
  // Readers open existing files as they are (the unlocked path) and read them; writers replace and
  // delete the same names (the locked path, delete on close); others take the region over and over
  // as the GPU command thread does; the host open sleeps now and then to widen every window. No
  // deadlock, every File opened is live and counted, and at the end the tree and the host agree.
  ScopedStore store;
  constexpr int kNames = 4;
  for (int i = 0; i < kNames; ++i) {
    store.WriteHost("f" + std::to_string(i) + ".dat", "start");
  }
  auto name = [](int i) { return "store:\\f" + std::to_string(i) + ".dat"; };
  std::atomic<uint64_t> slow_opens{0};
  store.vfs().set_before_unlocked_host_open([&](std::string_view) {
    thread_local std::minstd_rand random(
        uint32_t(std::hash<std::thread::id>{}(std::this_thread::get_id())));
    if (random() % 8 == 0) {
      slow_opens.fetch_add(1);
      std::this_thread::sleep_for(std::chrono::microseconds(random() % 2000));
    }
  });
  std::atomic<uint64_t> unlocked_opens{0};
  store.vfs().set_open_observer([&](const OpenFileEvent& e) {
    if (e.host_open_unlocked) unlocked_opens.fetch_add(1);
  });

  const auto end = Clock::now() + std::chrono::milliseconds(1500);
  std::atomic<int> unexpected{0};
  std::atomic<uint64_t> reads{0}, writes{0}, region_takes{0};
  std::atomic<double> worst_region_ms{0.0};
  std::vector<std::thread> threads;
  for (int r = 0; r < 4; ++r) {
    threads.emplace_back([&, r] {
      std::minstd_rand random(100 + r);
      while (Clock::now() < end) {
        rex::filesystem::File* file = nullptr;
        const X_STATUS status = store.Open(name(int(random() % kNames)), &file);
        if (status == X_STATUS_SUCCESS) {
          if (!file || file->entry()->open_files() == 0) {
            unexpected.fetch_add(1);
          } else {
            store.Read(file);
            reads.fetch_add(1);
          }
          if (file) file->Destroy();
        } else if (status != X_STATUS_NO_SUCH_FILE && status != X_STATUS_DELETE_PENDING) {
          unexpected.fetch_add(1);
        }
      }
    });
  }
  for (int w = 0; w < 2; ++w) {
    threads.emplace_back([&, w] {
      std::minstd_rand random(200 + w);
      while (Clock::now() < end) {
        rex::filesystem::File* file = nullptr;
        const X_STATUS status = store.Open(name(int(random() % kNames)), &file,
                                           FileDisposition::kOverwriteIf, FileAccess::kGenericWrite);
        if (status == X_STATUS_DELETE_PENDING) continue;
        if (status != X_STATUS_SUCCESS || !file) {
          unexpected.fetch_add(1);
          continue;
        }
        const char text[] = "written";
        size_t written = 0;
        file->WriteSync(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text), 7), 0,
                        &written);
        if (random() % 2) file->entry()->SetForDeletion(true);
        file->Destroy();
        writes.fetch_add(1);
      }
    });
  }
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&] {
      while (Clock::now() < end) {
        const auto before = Clock::now();
        { auto global_lock = rex::thread::global_critical_region::AcquireDirect(); }
        const double ms = Ms(Clock::now() - before);
        double worst = worst_region_ms.load();
        while (ms > worst && !worst_region_ms.compare_exchange_weak(worst, ms)) {
        }
        region_takes.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
    });
  }
  for (auto& thread : threads) thread.join();
  std::printf(
      "VFS unlocked open stress: %llu reads (%llu opened unlocked, %llu slowed), %llu writes, "
      "%llu region takes, the longest %.3f ms\n",
      static_cast<unsigned long long>(reads.load()),
      static_cast<unsigned long long>(unlocked_opens.load()),
      static_cast<unsigned long long>(slow_opens.load()),
      static_cast<unsigned long long>(writes.load()),
      static_cast<unsigned long long>(region_takes.load()), worst_region_ms.load());

  CHECK(unexpected.load() == 0);
  CHECK(reads.load() > 0);
  CHECK(writes.load() > 0);
  CHECK(unlocked_opens.load() > 0);
  for (int i = 0; i < kNames; ++i) {
    const auto host = store.root() / ("f" + std::to_string(i) + ".dat");
    const bool on_host = std::filesystem::exists(host);
    rex::filesystem::Entry* entry = store.vfs().ResolvePath(name(i));
    CHECK(on_host == (entry != nullptr));
    if (entry) {
      CHECK(entry->open_files() == 0);  // every File and every pin released
    }
  }
}
