#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

#include "sc/ecs/extract.hpp"
#include "sc/ecs/save.hpp"
#include "sc/ecs/scheduler.hpp"
#include "sc/io/codec.hpp"
#include "sc/threading/threading.hpp"

namespace {

  using sc::ecs::Entity;
  using sc::ecs::inheritedOf;
  using sc::ecs::InheritsFrom;
  using sc::ecs::World;

  struct Stats {
    float speed;
  };
  struct Armor {
    int32_t value;
  };
  struct Moved {
    float by;
  };

  std::vector<std::byte> written(World &world, const sc::ecs::SaveSchema &schema) {
    sc::ecs::WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(world));
    std::vector<std::byte> image(saver.maxImageBytes());
    image.resize(saver.writeTo(image));
    return image;
  }

} // namespace

TEST_CASE("an entity takes what it lacks from its prefab", "[ecs][inherit]") {
  World world;
  const Entity prefab = world.create();
  world.emplace<Stats>(prefab, 5.0f);
  const Entity entity = world.create();
  world.emplace<InheritsFrom>(entity, prefab);

  SECTION("what the prefab has") {
    REQUIRE(inheritedOf<Stats>(world, entity) != nullptr);
    CHECK(inheritedOf<Stats>(world, entity)->speed == 5.0f);
    CHECK(inheritedOf<Stats>(world, entity) == inheritedOf<Stats>(world, prefab));
    CHECK_FALSE(world.contains<Stats>(entity));
  }
  SECTION("a later change of the prefab as well") {
    world.get<Stats>(prefab).speed = 6.0f;
    CHECK(inheritedOf<Stats>(world, entity)->speed == 6.0f);
  }
  SECTION("what it has of its own first, and back again") {
    world.emplaceOrReplace<Stats>(entity, 8.0f);
    CHECK(inheritedOf<Stats>(world, entity)->speed == 8.0f);
    CHECK(inheritedOf<Stats>(world, prefab)->speed == 5.0f);
    world.erase<Stats>(entity);
    CHECK(inheritedOf<Stats>(world, entity)->speed == 5.0f);
  }
  SECTION("nothing if nobody has it") {
    CHECK(inheritedOf<Armor>(world, entity) == nullptr);
  }
  SECTION("a prefab of a prefab") {
    const Entity base = world.create();
    world.emplace<Armor>(base, 3);
    world.emplace<InheritsFrom>(prefab, base);
    REQUIRE(inheritedOf<Armor>(world, entity) != nullptr);
    CHECK(inheritedOf<Armor>(world, entity)->value == 3);
  }
  SECTION("nothing from a prefab that is gone, also with another entity in its slot") {
    world.destroy(prefab);
    CHECK(inheritedOf<Stats>(world, entity) == nullptr);
    const Entity again = world.create();
    REQUIRE(sc::ecs::indexOf(again) == sc::ecs::indexOf(prefab));
    world.emplace<Stats>(again, 99.0f);
    CHECK(inheritedOf<Stats>(world, entity) == nullptr);
  }
  SECTION("nothing of an entity that is gone") {
    world.destroy(entity);
    CHECK(inheritedOf<Stats>(world, entity) == nullptr);
  }
}

TEST_CASE("Inherited is a parameter of a system", "[ecs][inherit]") {
  sc::threading::init();
  World world;
  const Entity prefab = world.create();
  world.emplace<Stats>(prefab, 2.0f);
  std::vector<Entity> entities;
  for (uint32_t i = 0; i < 20000; ++i) {
    const Entity entity = world.create();
    world.emplace<InheritsFrom>(entity, prefab);
    world.emplace<Moved>(entity, 0.0f);
    if (i % 10 == 0) {
      world.emplace<Stats>(entity, 7.0f);
    }
    entities.push_back(entity);
  }

  SECTION("in a loop on all threads") {
    sc::ecs::Scheduler scheduler;
    scheduler.addParallel([](Entity entity, sc::ecs::Inherited<const Stats> stats, Moved &moved) {
      moved.by += stats.get(entity).speed;
    });
    scheduler.run(world);
    for (uint32_t i = 0; i < entities.size(); ++i) {
      CHECK(std::as_const(world).get<Moved>(entities[i]).by == (i % 10 == 0 ? 7.0f : 2.0f));
    }
  }
  SECTION("a prefab of a prefab, get and tryGet alike") {
    const Entity base = world.create();
    world.emplace<Armor>(base, 3);
    world.emplace<InheritsFrom>(prefab, base);
    const sc::ecs::Inherited<const Armor> armor{world};
    CHECK(armor.get(entities[1]).value == 3);
    CHECK(&armor.get(entities[1]) == armor.tryGet(entities[1]));
    const sc::ecs::Inherited<const Stats> stats{world};
    CHECK(stats.get(entities[0]).speed == 7.0f);
    CHECK(stats.get(entities[1]).speed == 2.0f);
  }
  SECTION("in a system, tryGet says no") {
    sc::ecs::Scheduler scheduler;
    bool none = false;
    scheduler.add([&](sc::ecs::Inherited<const Armor> armor) { none = armor.tryGet(entities[0]) == nullptr; });
    scheduler.run(world);
    CHECK(none);
  }
  SECTION("apart from one that writes what it reads, and next to one that reads") {
    sc::ecs::Scheduler scheduler;
    scheduler.add([](sc::ecs::Query<Stats>, sc::ecs::Query<Moved>) {}, "writes");
    scheduler.add([](sc::ecs::Inherited<const Stats>) {}, "inherits");
    scheduler.add([](sc::ecs::Query<const Stats>) {}, "reads");
    const auto stages = scheduler.stages();
    CHECK(stages.size() == 2);
  }
}

TEST_CASE("what inherits goes along with a save and an extract", "[ecs][inherit]") {
  sc::threading::init();
  World from;
  const Entity prefab = from.create();
  from.emplace<Stats>(prefab, 5.0f);
  const Entity entity = from.create();
  from.emplace<InheritsFrom>(entity, prefab);

  SECTION("saved, an entity of a prefab left out loses it") {
    struct Gone {};
    sc::ecs::SaveSchema schema;
    schema.bytes<Stats>("test/stats", 1);
    sc::ecs::saveInherits(schema, "test/inherits", 1);
    World to;
    REQUIRE(sc::ecs::loadWorld(to, schema, written(from, schema)).has_value());
    CHECK(inheritedOf<Stats>(to, entity)->speed == 5.0f);

    sc::ecs::SaveSchema leaving;
    leaving.bytes<Stats>("test/stats", 1);
    sc::ecs::saveInherits(leaving, "test/inherits", 1);
    leaving.skipEntitiesIf([&](Entity each) { return each == prefab; });
    World other;
    REQUIRE(sc::ecs::loadWorld(other, leaving, written(from, leaving)).has_value());
    CHECK(other.valid(entity));
    CHECK_FALSE(other.contains<InheritsFrom>(entity));
  }
  SECTION("extracted, if both are named") {
    World to;
    sc::ecs::Extractor<Stats, InheritsFrom> extractor{to};
    extractor.extract(from);
    CHECK(inheritedOf<Stats>(to, entity)->speed == 5.0f);
  }
}
