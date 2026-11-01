// A fuzzer for loadWorld, in the ASan build. Run by hand, with a time:
//   build-asan/tests/fuzz_save -max_total_time=60
// It starts from a real save, and repairs every checksum of what it tries.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "save_repair.hpp"
#include "sc/threading/threading.hpp"

// NOLINTNEXTLINE(readability-identifier-naming): as libFuzzer calls it
extern "C" int LLVMFuzzerInitialize(int *, char ***) {
  sc::threading::init();
  return 0;
}

namespace {

  const std::vector<std::byte> &seed() {
    static const std::vector<std::byte> image = sc::ecs::test::fuzzSeed();
    return image;
  }

} // namespace

// Its bytes are changes to the seed: where, and what to.
// NOLINTNEXTLINE(readability-identifier-naming): as libFuzzer calls it
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  std::vector<std::byte> image = seed();
  // Headers and meta block most of all: that is where the numbers are.
  sc::ecs::internal::SaveHeader header{};
  std::memcpy(&header, image.data(), sizeof(header));
  const auto metaAt = static_cast<size_t>(header.metaOffset);
  for (size_t i = 0; i + 4 <= size; i += 4) {
    uint16_t place = 0;
    std::memcpy(&place, data + i, sizeof(place));
    const size_t at = (data[i + 2] & 1u) != 0 ? place % image.size()
                                              : metaAt + (place % (image.size() - metaAt));
    image[at] = static_cast<std::byte>(data[i + 3]);
  }
  sc::ecs::test::repairChecksums(image);
  sc::ecs::test::loadAndWalk(image);
  return 0;
}
