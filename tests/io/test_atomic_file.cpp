#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "sc/io/atomic_file.hpp"
#include "sc/threading/threading.hpp"

namespace {

  using sc::io::AtomicFile;

  struct TempDir {
    std::filesystem::path path;

    TempDir() :
        path(std::filesystem::temp_directory_path() /
             ("sc_atomic_file_test_" + std::to_string(reinterpret_cast<uintptr_t>(this)))) {
      std::filesystem::create_directories(path);
    }
    ~TempDir() {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
  };

  std::string contentOf(const std::filesystem::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }

  void fillWith(AtomicFile &file, const std::string &text) {
    std::ranges::transform(text, file.bytes().begin(), [](char c) { return static_cast<std::byte>(c); });
  }

  void writeOld(const std::filesystem::path &path) { std::ofstream(path, std::ios::binary) << "old"; }

  [[nodiscard]] std::filesystem::path temporaryOf(std::filesystem::path path) {
    path += ".tmp";
    return path;
  }

} // namespace

TEST_CASE("an atomic file appears with what was written", "[io][atomic]") {
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  auto file = AtomicFile::create(path, 4096);
  REQUIRE(file.has_value());
  CHECK(file->bytes().size() == 4096);
  fillWith(*file, "new content");
  CHECK_FALSE(std::filesystem::exists(path));
  REQUIRE(file->commit(11).has_value());
  CHECK(contentOf(path) == "new content");
  CHECK(std::filesystem::file_size(path) == 11);
  CHECK_FALSE(std::filesystem::exists(temporaryOf(path)));
}

TEST_CASE("an atomic file takes the place of the old one", "[io][atomic]") {
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  writeOld(path);
  auto file = AtomicFile::create(path, 100);
  REQUIRE(file.has_value());
  fillWith(*file, "new");
  // Nobody sees it before commit.
  CHECK(contentOf(path) == "old");
  REQUIRE(file->commit(3).has_value());
  CHECK(contentOf(path) == "new");
}

TEST_CASE("an atomic file that is not committed leaves all as it was", "[io][atomic]") {
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  writeOld(path);
  {
    auto file = AtomicFile::create(path, 100);
    REQUIRE(file.has_value());
    fillWith(*file, "new");
  }
  CHECK(contentOf(path) == "old");
  CHECK_FALSE(std::filesystem::exists(temporaryOf(path)));
}

TEST_CASE("an atomic file can be empty", "[io][atomic]") {
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  auto file = AtomicFile::create(path, 0);
  REQUIRE(file.has_value());
  REQUIRE(file->commit(0).has_value());
  CHECK(std::filesystem::file_size(path) == 0);
}

TEST_CASE("an atomic file can be moved", "[io][atomic]") {
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  auto file = AtomicFile::create(path, 100);
  REQUIRE(file.has_value());
  AtomicFile moved = std::move(*file);
  fillWith(moved, "moved");
  REQUIRE(moved.commit(5).has_value());
  CHECK(contentOf(path) == "moved");
}

TEST_CASE("an atomic file overwrites what a crash left behind", "[io][atomic]") {
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  writeOld(temporaryOf(path));
  auto file = AtomicFile::create(path, 100);
  REQUIRE(file.has_value());
  fillWith(*file, "new");
  REQUIRE(file->commit(3).has_value());
  CHECK(contentOf(path) == "new");
}

TEST_CASE("an atomic file in a directory that is not there is an error", "[io][atomic]") {
  const TempDir directory;
  CHECK_FALSE(AtomicFile::create(directory.path / "none" / "file.sav", 100).has_value());
}

TEST_CASE("an atomic file with no room for it is an error, and the old one stays", "[io][atomic]") {
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  writeOld(path);
  // No disk has that.
  CHECK_FALSE(AtomicFile::create(path, size_t{1} << 60).has_value());
  CHECK(contentOf(path) == "old");
  CHECK_FALSE(std::filesystem::exists(temporaryOf(path)));
}

TEST_CASE("an atomic file can be written from several threads", "[io][atomic]") {
  sc::threading::init();
  const TempDir directory;
  const std::filesystem::path path = directory.path / "file.sav";
  constexpr size_t SIZE = size_t{1} << 22;
  auto file = AtomicFile::create(path, SIZE);
  REQUIRE(file.has_value());
  const std::span<std::byte> bytes = file->bytes();
  sc::threading::parallelFor(SIZE, 4096, [&](size_t first, size_t last) {
    for (size_t i = first; i < last; ++i) {
      bytes[i] = static_cast<std::byte>(i % 251);
    }
  });
  REQUIRE(file->commit(SIZE).has_value());
  const std::string content = contentOf(path);
  REQUIRE(content.size() == SIZE);
  bool same = true;
  for (size_t i = 0; i < SIZE; ++i) {
    same = same && static_cast<unsigned char>(content[i]) == i % 251;
  }
  CHECK(same);
}
