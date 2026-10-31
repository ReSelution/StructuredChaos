#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

#include "sc/io/codec.hpp"

namespace {

  using sc::io::Codec;

  std::vector<std::byte> repeating(size_t size) {
    std::vector<std::byte> bytes(size);
    for (size_t i = 0; i < size; ++i) {
      bytes[i] = static_cast<std::byte>((i / 64) % 7);
    }
    return bytes;
  }

  std::vector<std::byte> randomBytes(size_t size, uint32_t seed) {
    std::mt19937 generator(seed);
    std::uniform_int_distribution<int> byte(0, 255);
    std::vector<std::byte> bytes(size);
    std::ranges::generate(bytes, [&] { return static_cast<std::byte>(byte(generator)); });
    return bytes;
  }

  std::vector<std::byte> packed(const Codec &codec, std::span<const std::byte> raw) {
    std::vector<std::byte> out(codec.maxPacked(raw.size()));
    out.resize(codec.pack(raw, out));
    return out;
  }

  const Codec &anyCodec() {
    const auto place = GENERATE(Catch::Generators::range(size_t{0}, sc::io::builtInCodecs().size()));
    return *sc::io::builtInCodecs()[place];
  }

} // namespace

TEST_CASE("every codec gives back what it packed", "[codec]") {
  const Codec &codec = anyCodec();
  const size_t size = GENERATE(size_t{0}, size_t{1}, size_t{4096}, size_t{1} << 20);
  const std::vector<std::byte> raw = GENERATE_COPY(repeating(size), randomBytes(size, 1));
  const std::vector<std::byte> block = packed(codec, raw);
  REQUIRE(block.size() <= codec.maxPacked(raw.size()));

  // With guards around it, to see a write past the end.
  std::vector<std::byte> room(raw.size() + 32, std::byte{0xAB});
  REQUIRE(codec.unpack(block, std::span{room}.first(raw.size())));
  CHECK(std::ranges::equal(std::span{room}.first(raw.size()), raw));
  CHECK(std::ranges::all_of(std::span{room}.last(32), [](std::byte b) { return b == std::byte{0xAB}; }));
}

TEST_CASE("the ids of the codecs are their own and fixed", "[codec]") {
  // A file keeps these numbers: they are written out on purpose.
  CHECK(sc::io::noneCodec().id() == 0);
  if (const Codec *const zstd = sc::io::zstdCodec()) {
    CHECK(zstd->id() == 1);
  }
  if (const Codec *const lz4 = sc::io::lz4Codec()) {
    CHECK(lz4->id() == 2);
  }
  std::set<uint32_t> ids;
  for (const Codec *const codec: sc::io::builtInCodecs()) {
    CHECK(ids.insert(codec->id()).second);
    CHECK(codec->id() < sc::io::FIRST_CUSTOM_CODEC_ID);
  }
  CHECK(ids.contains(sc::io::defaultCodec().id()));
}

TEST_CASE("the default codec is the first of zstd, LZ4 and none the build has", "[codec]") {
  const Codec *expected = sc::io::zstdCodec();
  if (expected == nullptr) {
    expected = sc::io::lz4Codec();
  }
  if (expected == nullptr) {
    expected = &sc::io::noneCodec();
  }
  CHECK(&sc::io::defaultCodec() == expected);
}

TEST_CASE("a compressing codec makes repeating data smaller", "[codec]") {
  const std::vector<std::byte> raw = repeating(size_t{1} << 16);
  for (const Codec *const codec: {sc::io::zstdCodec(), sc::io::lz4Codec()}) {
    if (codec != nullptr) {
      CHECK(packed(*codec, raw).size() < raw.size() / 10);
    }
  }
}

TEST_CASE("pack refuses an output below maxPacked", "[codec]") {
  const Codec &codec = anyCodec();
  const std::vector<std::byte> raw = repeating(4096);
  std::vector<std::byte> out(codec.maxPacked(raw.size()) - 1);
  CHECK_THROWS_AS(codec.pack(raw, out), std::length_error);
}

TEST_CASE("unpack says no to a wrong size", "[codec]") {
  const Codec &codec = anyCodec();
  const std::vector<std::byte> raw = repeating(4096);
  const std::vector<std::byte> block = packed(codec, raw);

  SECTION("an output too small: nothing is written past it") {
    std::vector<std::byte> room(raw.size(), std::byte{0xAB});
    CHECK_FALSE(codec.unpack(block, std::span{room}.first(raw.size() - 1)));
    CHECK(room.back() == std::byte{0xAB});
  }
  SECTION("an output too large") {
    std::vector<std::byte> out(raw.size() + 1);
    CHECK_FALSE(codec.unpack(block, out));
  }
  SECTION("a block that is cut off") {
    std::vector<std::byte> out(raw.size());
    CHECK_FALSE(codec.unpack(std::span{block}.first(block.size() - 1), out));
  }
  SECTION("no block at all") {
    std::vector<std::byte> out(raw.size());
    CHECK_FALSE(codec.unpack({}, out));
  }
}

TEST_CASE("a small block cannot unpack beyond the output", "[codec]") {
  const Codec &codec = anyCodec();
  // Packs to very little and asks for much: what a bomb in a file looks like.
  const std::vector<std::byte> raw(size_t{1} << 24, std::byte{0});
  const std::vector<std::byte> block = packed(codec, raw);
  std::vector<std::byte> room(4096 + 32, std::byte{0xAB});
  CHECK_FALSE(codec.unpack(block, std::span{room}.first(4096)));
  CHECK(std::ranges::all_of(std::span{room}.last(32), [](std::byte b) { return b == std::byte{0xAB}; }));
}

// Run under ASan and UBSan by CI: what counts here is that nothing reads or
// writes out of bounds. Whether a changed block is noticed is up to the
// checksum of the caller, see Codec::unpack.
TEST_CASE("unpack survives damaged and random blocks", "[codec]") {
  const Codec &codec = anyCodec();
  const std::vector<std::byte> raw = repeating(4096);
  const std::vector<std::byte> good = packed(codec, raw);
  std::vector<std::byte> out(raw.size());

  SECTION("every byte of the block flipped in turn") {
    for (size_t at = 0; at < std::min(good.size(), size_t{2048}); ++at) {
      std::vector<std::byte> bad = good;
      bad[at] ^= std::byte{0xFF};
      [[maybe_unused]] const bool accepted = codec.unpack(bad, out);
    }
  }
  SECTION("random bytes") {
    for (uint32_t seed = 0; seed < 2000; ++seed) {
      const std::vector<std::byte> bad = randomBytes((seed % 512) + 1, seed);
      [[maybe_unused]] const bool accepted = codec.unpack(bad, out);
    }
  }
}

TEST_CASE("a codec can be used from several threads at once", "[codec]") {
  const Codec &codec = anyCodec();
  std::atomic<size_t> wrong{0};
  std::vector<std::thread> threads;
  for (uint32_t thread = 0; thread < 8; ++thread) {
    threads.emplace_back([&, thread] {
      const std::vector<std::byte> raw = randomBytes(1 << 16, thread);
      std::vector<std::byte> out(raw.size());
      for (int round = 0; round < 20; ++round) {
        const std::vector<std::byte> block = packed(codec, raw);
        if (!codec.unpack(block, out) || out != raw) {
          wrong.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (std::thread &thread: threads) {
    thread.join();
  }
  CHECK(wrong.load(std::memory_order_relaxed) == 0);
}

namespace {

  // What a user of the library adds: the block backwards.
  class ReversingCodec final : public Codec {
  public:
    [[nodiscard]] uint32_t id() const noexcept override { return sc::io::FIRST_CUSTOM_CODEC_ID; }
    [[nodiscard]] size_t maxPacked(size_t raw) const noexcept override { return raw; }
    [[nodiscard]] size_t pack(std::span<const std::byte> raw, std::span<std::byte> out) const override {
      std::ranges::copy(raw | std::views::reverse, out.begin());
      return raw.size();
    }
    [[nodiscard]] bool unpack(std::span<const std::byte> packed, std::span<std::byte> out) const override {
      if (packed.size() != out.size()) {
        return false;
      }
      std::ranges::copy(packed | std::views::reverse, out.begin());
      return true;
    }
  };

} // namespace

TEST_CASE("a codec of the user works through the same interface", "[codec]") {
  const ReversingCodec reversing;
  const Codec &codec = reversing;
  const std::vector<std::byte> raw = randomBytes(256, 3);
  const std::vector<std::byte> block = packed(codec, raw);
  CHECK(block != raw);
  std::vector<std::byte> out(raw.size());
  REQUIRE(codec.unpack(block, out));
  CHECK(out == raw);
}
