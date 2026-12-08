#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "sc/ecs/runtime.hpp"
#include "sc/threading/threading.hpp"

namespace {

  using namespace sc::ecs;

  // Counts how many there are, to see that each is ended once.
  struct Counted {
    static inline std::atomic<int> alive{0};
    std::string text = "new";
    Counted() { ++alive; }
    Counted(const Counted &other) : text(other.text) { ++alive; }
    Counted(Counted &&other) noexcept : text(std::move(other.text)) { ++alive; }
    Counted &operator=(const Counted &) = delete;
    Counted &operator=(Counted &&) = delete;
    ~Counted() { --alive; }
  };

  struct alignas(64) Wide {
    std::array<std::byte, 64> bytes;
  };

} // namespace

TEST_CASE("a runtime component of bytes", "[ecs][runtime]") {
  World world;
  const RuntimeComponent health = registerComponent(world, {.name = "health", .size = 4, .align = 4});
  const Entity entity = world.create();
  CHECK_FALSE(contains(world, health, entity));
  CHECK(tryGet(world, health, entity) == nullptr);

  const float full = 100.0f;
  auto *const value = static_cast<float *>(emplace(world, health, entity, &full));
  REQUIRE(value != nullptr);
  CHECK(*value == 100.0f);
  CHECK(contains(world, health, entity));
  CHECK(tryGet(world, health, entity) == value);

  SECTION("an entity that has it keeps it") {
    const float other = 1.0f;
    CHECK(emplace(world, health, entity, &other) == value);
    CHECK(*value == 100.0f);
  }
  SECTION("without a value it is zero") {
    const Entity second = world.create();
    CHECK(*static_cast<float *>(emplace(world, health, second)) == 0.0f);
  }
  SECTION("erase") {
    CHECK(erase(world, health, entity));
    CHECK_FALSE(erase(world, health, entity));
    CHECK_FALSE(contains(world, health, entity));
  }
  SECTION("it goes with its entity, and nothing is left for the next in the slot") {
    world.destroy(entity);
    CHECK_FALSE(contains(world, health, entity));
    CHECK(tryGet(world, health, entity) == nullptr);
    CHECK(emplace(world, health, entity) == nullptr);
    const Entity again = world.create();
    REQUIRE(indexOf(again) == indexOf(entity));
    CHECK_FALSE(contains(world, health, again));
  }
}

TEST_CASE("runtime components of a name are one, in every size", "[ecs][runtime]") {
  World world;
  const RuntimeComponent one = registerComponent(world, {.name = "a", .size = 24, .align = 8});

  SECTION("found again") {
    const RuntimeComponent again = registerComponent(world, {.name = "a", .size = 24, .align = 8});
    const Entity entity = world.create();
    void *const value = emplace(world, one, entity);
    CHECK(tryGet(world, again, entity) == value);
    CHECK(tryGet(world, findComponent(world, "a"), entity) == value);
    CHECK_FALSE(findComponent(world, "none"));
  }
  SECTION("described otherwise") {
    CHECK_THROWS_AS(registerComponent(world, {.name = "a", .size = 32, .align = 8}), std::logic_error);
  }
  SECTION("two of one size do not share a column") {
    const RuntimeComponent other = registerComponent(world, {.name = "b", .size = 24, .align = 8});
    const Entity entity = world.create();
    emplace(world, one, entity);
    CHECK_FALSE(contains(world, other, entity));
  }
  SECTION("what cannot be") {
    CHECK_THROWS_AS(registerComponent(world, {.name = "", .size = 8}), std::logic_error);
    CHECK_THROWS_AS(registerComponent(world, {.name = "c", .size = 8, .align = 3}), std::logic_error);
    CHECK_THROWS_AS(registerComponent(world, {.name = "c", .size = 8, .align = 8192}), std::logic_error);
    CHECK_THROWS_AS(registerComponent(world, {.name = "c", .size = (size_t{1} << 20) + 1}), std::logic_error);
    auto noCopy = runtimeDescOf<Counted>("c");
    noCopy.copy = nullptr;
    noCopy.move = nullptr;
    CHECK_THROWS_AS(registerComponent(world, noCopy), std::logic_error);
  }
  SECTION("every size holds its bytes") {
    const size_t size = 4096;
    for (size_t bytes = 1; bytes <= size; bytes = (bytes * 2) + 1) {
      const RuntimeComponent each =
          registerComponent(world, {.name = std::to_string(bytes), .size = bytes, .align = 1});
      const std::vector<std::byte> from(bytes, std::byte{7});
      std::vector<Entity> entities(3);
      world.create(std::span<Entity>{entities});
      for (const Entity entity: entities) {
        const void *const value = emplace(world, each, entity, from.data());
        CHECK(std::memcmp(value, from.data(), bytes) == 0);
      }
    }
  }
  SECTION("a value takes what it is, not a block") {
    const RuntimeComponent odd = registerComponent(world, {.name = "odd", .size = 33, .align = 1});
    const RuntimeComponent counted = registerComponent(world, runtimeDescOf<Counted>("counted"));
    std::vector<Entity> entities(2);
    world.create(std::span<Entity>{entities});
    REQUIRE(indexOf(entities[1]) == indexOf(entities[0]) + 1);
    const auto distance = [&](RuntimeComponent component) {
      const auto *const first = static_cast<const std::byte *>(emplace(world, component, entities[0]));
      const auto *const second = static_cast<const std::byte *>(emplace(world, component, entities[1]));
      return static_cast<size_t>(second - first);
    };
    CHECK(distance(odd) == 33);
    CHECK(distance(counted) == sizeof(Counted));
  }
  SECTION("a size rounded up to its align") {
    const RuntimeComponent odd = registerComponent(world, {.name = "odd", .size = 33, .align = 8});
    std::vector<Entity> entities(2);
    world.create(std::span<Entity>{entities});
    const auto *const first = static_cast<const std::byte *>(emplace(world, odd, entities[0]));
    const auto *const second = static_cast<const std::byte *>(emplace(world, odd, entities[1]));
    CHECK(second - first == 40);
  }
  SECTION("larger than a page of the OS") {
    const RuntimeComponent large = registerComponent(world, {.name = "large", .size = 70000, .align = 8});
    const std::vector<std::byte> from(70000, std::byte{9});
    std::vector<Entity> entities(PAGE_SIZE + 10);
    world.create(std::span<Entity>{entities});
    bool same = true;
    for (const Entity entity: {entities.front(), entities.back()}) {
      same = same && std::memcmp(emplace(world, large, entity, from.data()), from.data(), from.size()) == 0;
    }
    CHECK(same);
    CHECK(erase(world, large, entities.front()));
  }
  SECTION("the largest and the widest") {
    const RuntimeComponent large = registerComponent(world, {.name = "large", .size = 4096, .align = 64});
    const RuntimeComponent wide = registerComponent(world, runtimeDescOf<Wide>("wide"));
    const Entity entity = world.create();
    CHECK(reinterpret_cast<uintptr_t>(emplace(world, large, entity)) % 64 == 0);
    CHECK(reinterpret_cast<uintptr_t>(emplace(world, wide, entity)) % 64 == 0);
  }
}

TEST_CASE("a runtime component with functions", "[ecs][runtime]") {
  Counted::alive = 0;
  {
    World world;
    const RuntimeComponent counted = registerComponent(world, runtimeDescOf<Counted>("counted"));
    const Entity entity = world.create();

    auto *const value = static_cast<Counted *>(emplace(world, counted, entity));
    REQUIRE(value != nullptr);
    CHECK(reinterpret_cast<uintptr_t>(value) % alignof(Counted) == 0);
    CHECK(value->text == "new");
    CHECK(Counted::alive == 1);

    SECTION("copied from another") {
      value->text = "a text that is too long to be kept in the string itself";
      const Entity second = world.create();
      auto *const copy = static_cast<Counted *>(emplace(world, counted, second, value));
      CHECK(copy->text == value->text);
      CHECK(Counted::alive == 2);
    }
    SECTION("ended by erase") {
      CHECK(erase(world, counted, entity));
      CHECK(Counted::alive == 0);
    }
    SECTION("ended by destroy") {
      world.destroy(entity);
      CHECK(Counted::alive == 0);
    }
    SECTION("ended by a destroy of many") {
      std::vector<Entity> entities(5000);
      world.create(std::span<Entity>{entities});
      for (const Entity each: entities) {
        emplace(world, counted, each);
      }
      CHECK(Counted::alive == 5001);
      world.destroy(std::span<const Entity>{entities});
      CHECK(Counted::alive == 1);
    }
    SECTION("ended with the world") {
      std::vector<Entity> entities(5000);
      world.create(std::span<Entity>{entities});
      for (const Entity each: entities) {
        emplace(world, counted, each);
      }
    }
  }
  CHECK(Counted::alive == 0);
}

TEST_CASE("a copy that cannot be says so", "[ecs][runtime]") {
  World world;
  auto desc = runtimeDescOf<Counted>("counted");
  desc.copy = nullptr;
  const RuntimeComponent counted = registerComponent(world, desc);
  const Entity entity = world.create();
  void *const value = emplace(world, counted, entity);
  CHECK_THROWS_AS(emplace(world, counted, world.create(), value), std::logic_error);
}

TEST_CASE("a tag at runtime", "[ecs][runtime]") {
  World world;
  const RuntimeComponent tag = registerComponent(world, {.name = "tag"});
  const Entity entity = world.create();
  CHECK(emplace(world, tag, entity) == nullptr);
  CHECK(contains(world, tag, entity));
  CHECK(tryGet(world, tag, entity) == nullptr);
  CHECK(erase(world, tag, entity));
  CHECK_FALSE(contains(world, tag, entity));
}

TEST_CASE("a loop over runtime components", "[ecs][runtime]") {
  World world;
  const RuntimeComponent a = registerComponent(world, {.name = "a", .size = 4, .align = 4});
  const RuntimeComponent b = registerComponent(world, {.name = "b", .size = 8, .align = 8});
  const RuntimeComponent tag = registerComponent(world, {.name = "tag"});
  std::vector<Entity> entities(size_t{3} * PAGE_SIZE);
  world.create(std::span<Entity>{entities});
  size_t wanted = 0;
  for (size_t i = 0; i < entities.size(); ++i) {
    const auto number = static_cast<int32_t>(i);
    emplace(world, a, entities[i], &number);
    if (i % 2 == 0) {
      const auto twice = int64_t{number} * 2;
      emplace(world, b, entities[i], &twice);
      if (i % 3 == 0) {
        emplace(world, tag, entities[i]);
        ++wanted;
      }
    }
  }

  SECTION("of one") {
    size_t seen = 0;
    bool same = true;
    const std::array one{a};
    each(world, one, [&](Entity entity, std::span<void *const> values) {
      same = same && entities[static_cast<size_t>(*static_cast<int32_t *>(values[0]))] == entity;
      ++seen;
    });
    CHECK(seen == entities.size());
    CHECK(same);
  }
  SECTION("of those that have all") {
    size_t seen = 0;
    bool same = true;
    const std::array all{a, b, tag};
    each(world, all, [&](Entity entity, std::span<void *const> values) {
      same = same && values.size() == 3 && world.valid(entity) && contains(world, tag, entity);
      same = same && *static_cast<int64_t *>(values[1]) == int64_t{*static_cast<int32_t *>(values[0])} * 2;
      same = same && values[2] == nullptr;
      ++seen;
    });
    CHECK(seen == wanted);
    CHECK(same);
  }
  SECTION("of none is refused") {
    CHECK_THROWS_AS(each(world, std::span<const RuntimeComponent>{}, [](Entity, std::span<void *const>) {}),
                    std::logic_error);
  }
}

TEST_CASE("runtime components stand next to those of types", "[ecs][runtime]") {
  struct Typed {
    int32_t value;
  };
  World world;
  const RuntimeComponent runtime = registerComponent(world, {.name = "runtime", .size = 4, .align = 4});
  const Entity entity = world.create();
  world.emplace<Typed>(entity, 5);
  const int32_t seven = 7;
  emplace(world, runtime, entity, &seven);
  CHECK(std::as_const(world).get<Typed>(entity).value == 5);
  CHECK(*static_cast<int32_t *>(tryGet(world, runtime, entity)) == 7);
}

TEST_CASE("threads add and remove runtime components of their own entities", "[ecs][runtime]") {
  sc::threading::init();
  Counted::alive = 0;
  {
    World world;
    const RuntimeComponent counted = registerComponent(world, runtimeDescOf<Counted>("counted"));
    std::vector<Entity> entities(size_t{4} * PAGE_SIZE);
    world.create(std::span<Entity>{entities});
    sc::threading::parallelFor(entities.size(), 1, SIZE_MAX, [&](size_t first, size_t last) {
      for (size_t i = first; i < last; ++i) {
        emplace(world, counted, entities[i]);
      }
    });
    CHECK(Counted::alive == static_cast<int>(entities.size()));
    sc::threading::parallelFor(entities.size(), 1, SIZE_MAX, [&](size_t first, size_t last) {
      for (size_t i = first; i < last; ++i) {
        if (i % 2 == 0) {
          erase(world, counted, entities[i]);
        }
      }
    });
    CHECK(Counted::alive == static_cast<int>(entities.size() / 2));
  }
  CHECK(Counted::alive == 0);
}
