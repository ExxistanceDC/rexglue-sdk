/**
 * Unit tests for FileHandle::OpenExisting access mode handling and host reads.
 *
 * Covers the host-side handle only; guest path translation is out of scope.
 */

#include <array>
#include <cstdint>
#include <filesystem>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include <rex/filesystem.h>
#include <rex/memory/utils.h>

using rex::filesystem::FileAccess;
using rex::filesystem::FileHandle;

namespace {

constexpr std::string_view kPayload = "rexglue";

class ScopedTempFile {
 public:
  ScopedTempFile() {
    path_ = std::filesystem::temp_directory_path() /
            ("rexglue_filesystem_test_" + std::to_string(counter_++) + ".bin");
    FILE* file = rex::filesystem::OpenFile(path_, "wb");
    REQUIRE(file != nullptr);
    fwrite(kPayload.data(), 1, kPayload.size(), file);
    fclose(file);
  }
  ~ScopedTempFile() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
  static inline int counter_ = 0;
};

// Two host pages; the second is inaccessible, like a reserved-but-uncommitted guest page.
class ScopedGuardedPages {
 public:
  ScopedGuardedPages() : page_(rex::memory::page_size()) {
    base_ = static_cast<uint8_t*>(
        rex::memory::AllocFixed(nullptr, 2 * page_, rex::memory::AllocationType::kReserveCommit,
                                rex::memory::PageAccess::kReadWrite));
    REQUIRE(base_ != nullptr);
    REQUIRE(rex::memory::Protect(base_ + page_, page_, rex::memory::PageAccess::kNoAccess));
  }
  ~ScopedGuardedPages() {
    rex::memory::DeallocFixed(base_, 0, rex::memory::DeallocationType::kRelease);
  }

  // Start of the inaccessible page.
  uint8_t* guard() const { return base_ + page_; }
  size_t page_size() const { return page_; }

 private:
  size_t page_;
  uint8_t* base_ = nullptr;
};

}  // namespace

TEST_CASE("OpenExisting read-only handle reads", "[filesystem]") {
  ScopedTempFile temp;
  auto handle = FileHandle::OpenExisting(temp.path(), FileAccess::kGenericRead);
  REQUIRE(handle != nullptr);

  std::array<uint8_t, 16> buffer{};
  size_t bytes_read = 0;
  REQUIRE(handle->Read(0, buffer.data(), kPayload.size(), &bytes_read));
  CHECK(bytes_read == kPayload.size());
  CHECK(std::string_view(reinterpret_cast<char*>(buffer.data()), bytes_read) == kPayload);
}

TEST_CASE("OpenExisting read+write handle retains read access", "[filesystem]") {
  ScopedTempFile temp;
  auto handle = FileHandle::OpenExisting(
      temp.path(), FileAccess::kGenericRead | FileAccess::kGenericWrite |
                       FileAccess::kFileReadData | FileAccess::kFileWriteData);
  REQUIRE(handle != nullptr);

  std::array<uint8_t, 16> buffer{};
  size_t bytes_read = 0;
  REQUIRE(handle->Read(0, buffer.data(), kPayload.size(), &bytes_read));
  CHECK(bytes_read == kPayload.size());

  const uint8_t patch = 'X';
  size_t bytes_written = 0;
  REQUIRE(handle->Write(0, &patch, 1, &bytes_written));
  CHECK(bytes_written == 1);

  REQUIRE(handle->Read(0, buffer.data(), 1, &bytes_read));
  CHECK(buffer[0] == patch);
}

TEST_CASE("OpenExisting kGenericAll grants both directions", "[filesystem]") {
  ScopedTempFile temp;
  auto handle = FileHandle::OpenExisting(temp.path(), FileAccess::kGenericAll);
  REQUIRE(handle != nullptr);

  const uint8_t patch = 'Z';
  size_t bytes_written = 0;
  REQUIRE(handle->Write(0, &patch, 1, &bytes_written));
  CHECK(bytes_written == 1);

  std::array<uint8_t, 4> buffer{};
  size_t bytes_read = 0;
  REQUIRE(handle->Read(0, buffer.data(), 1, &bytes_read));
  CHECK(buffer[0] == patch);
}

TEST_CASE("OpenExisting write-only handle writes at the requested offset", "[filesystem]") {
  ScopedTempFile temp;
  auto handle = FileHandle::OpenExisting(temp.path(),
                                         FileAccess::kGenericWrite | FileAccess::kFileAppendData);
  REQUIRE(handle != nullptr);

  const uint8_t patch = 'Q';
  size_t bytes_written = 0;
  REQUIRE(handle->Write(1, &patch, 1, &bytes_written));
  CHECK(bytes_written == 1);
  handle->Flush();
  handle.reset();

  auto reader = FileHandle::OpenExisting(temp.path(), FileAccess::kGenericRead);
  REQUIRE(reader != nullptr);
  std::array<uint8_t, 16> buffer{};
  size_t bytes_read = 0;
  REQUIRE(reader->Read(0, buffer.data(), kPayload.size(), &bytes_read));
  CHECK(bytes_read == kPayload.size());
  CHECK(buffer[1] == patch);
}

TEST_CASE("OpenExisting failed read reports zero bytes", "[filesystem]") {
  ScopedTempFile temp;
  auto handle = FileHandle::OpenExisting(temp.path(), FileAccess::kGenericWrite);
  REQUIRE(handle != nullptr);

  std::array<uint8_t, 16> buffer{};
  size_t bytes_read = 0xDEAD;
  CHECK_FALSE(handle->Read(0, buffer.data(), buffer.size(), &bytes_read));
  CHECK(bytes_read == 0);
}

// Guest heaps commit on demand, so a read buffer can run past accessible memory beyond the bytes
// the file can deliver. As on the console, only the delivered bytes may matter.
TEST_CASE("Read into a buffer that runs into inaccessible memory", "[filesystem]") {
  ScopedTempFile temp;
  auto handle = FileHandle::OpenExisting(temp.path(), FileAccess::kGenericRead);
  REQUIRE(handle != nullptr);

  ScopedGuardedPages pages;
  constexpr size_t kAccessible = 16;
  uint8_t* buffer = pages.guard() - kAccessible;
  const size_t length = kAccessible + pages.page_size();

  size_t bytes_read = 0xDEAD;
  SECTION("whole file") {
    REQUIRE(handle->Read(0, buffer, length, &bytes_read));
    CHECK(bytes_read == kPayload.size());
    CHECK(std::string_view(reinterpret_cast<char*>(buffer), bytes_read) == kPayload);
  }
  SECTION("tail of the file") {
    REQUIRE(handle->Read(3, buffer, length, &bytes_read));
    CHECK(bytes_read == kPayload.size() - 3);
    CHECK(std::string_view(reinterpret_cast<char*>(buffer), bytes_read) == kPayload.substr(3));
  }
  SECTION("at end of file") {
    CHECK_FALSE(handle->Read(kPayload.size(), buffer, length, &bytes_read));
    CHECK(bytes_read == 0);
  }
  SECTION("past end of file") {
    CHECK_FALSE(handle->Read(kPayload.size() + 100, buffer, length, &bytes_read));
    CHECK(bytes_read == 0);
  }
}
