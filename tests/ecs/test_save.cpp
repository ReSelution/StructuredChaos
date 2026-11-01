#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <type_traits>
#include <fstream>
#include <latch>
#include <new>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <system_error>
#include <utility>
#include <vector>

#include "sc/ecs/save.hpp"
#include "sc/ecs/scheduler.hpp"
#include "sc/io/codec.hpp"
#include "sc/io/file_reader.hpp"
#include "sc/threading/threading.hpp"

#include "save_repair.hpp"

namespace {

  using sc::ecs::Entity;
  using sc::ecs::LoadError;
  using sc::ecs::loadWorld;
  using sc::ecs::PAGE_SIZE;
  using sc::ecs::SaveSchema;
  using sc::ecs::World;
  using sc::ecs::WorldSaver;

  struct Position {
    float x;
    float y;
  };
  struct Health {
    int32_t value;
  };
  struct Target {
    Entity entity;
  };
  struct Marked {};
  struct Npc {
    int32_t important;
  };
  struct Temporary {};
  struct Particle {
    std::string name;
  };
  struct Unnamed {
    int32_t value;
  };
  struct GameClock {
    double seconds = 0.0;
  };

  std::vector<std::byte> save(World &world, const SaveSchema &schema,
                              const sc::io::Codec &codec = sc::io::defaultCodec()) {
    WorldSaver saver{schema, codec};
    REQUIRE(saver.snapshot(world));
    std::vector<std::byte> image(saver.maxImageBytes());
    image.resize(saver.writeTo(image));
    return image;
  }

  SaveSchema basicSchema() {
    SaveSchema schema;
    schema.bytes<Position>("test/position", 1);
    schema.bytes<Health>("test/health", 1);
    schema.bytes<Target>("test/target", 1);
    schema.bytes<Marked>("test/marked", 1);
    return schema;
  }

  // Full pages, pages with holes, destroyed entities, tags and handles.
  std::vector<Entity> fillWorld(World &world, uint32_t count = (3 * PAGE_SIZE) + 100) {
    std::vector<Entity> entities;
    for (uint32_t i = 0; i < count; ++i) {
      entities.push_back(world.create());
    }
    for (uint32_t i = 0; i < count; ++i) {
      world.emplace<Position>(entities[i], static_cast<float>(i), 1.0f);
      if (i % 3 == 0) {
        world.emplace<Health>(entities[i], static_cast<int32_t>(i));
      }
      if (i % 5 == 0) {
        world.emplace<Target>(entities[i], entities[i / 2]);
      }
      if (i % 64 == 0) {
        world.emplace<Marked>(entities[i]);
      }
    }
    std::vector<Entity> living;
    for (uint32_t i = 0; i < count; ++i) {
      if (i % 7 == 6) {
        world.destroy(entities[i]);
      } else {
        living.push_back(entities[i]);
      }
    }
    return living;
  }

  void checkSameWorld(World &from, World &to, std::span<const Entity> living) {
    CHECK(to.alive() == from.alive());
    bool same = true;
    for (const Entity entity: living) {
      same = same && to.valid(entity);
      same = same && to.contains<Position>(entity) == from.contains<Position>(entity);
      same = same && to.contains<Health>(entity) == from.contains<Health>(entity);
      same = same && to.contains<Target>(entity) == from.contains<Target>(entity);
      same = same && to.contains<Marked>(entity) == from.contains<Marked>(entity);
      if (from.contains<Position>(entity)) {
        same = same && std::as_const(to).get<Position>(entity).x == std::as_const(from).get<Position>(entity).x;
      }
      if (from.contains<Health>(entity)) {
        same = same && std::as_const(to).get<Health>(entity).value == std::as_const(from).get<Health>(entity).value;
      }
      if (from.contains<Target>(entity)) {
        same = same && std::as_const(to).get<Target>(entity).entity == std::as_const(from).get<Target>(entity).entity;
      }
    }
    CHECK(same);
  }

} // namespace

TEST_CASE("a saved world comes back the same", "[ecs][save]") {
  sc::threading::init();
  const auto place = GENERATE(Catch::Generators::range(size_t{0}, sc::io::builtInCodecs().size()));
  const sc::io::Codec &codec = *sc::io::builtInCodecs()[place];
  const SaveSchema schema = basicSchema();
  World from;
  const std::vector<Entity> living = fillWorld(from);
  const std::vector<std::byte> image = save(from, schema, codec);

  World to;
  const auto loaded = loadWorld(to, schema, image);
  REQUIRE(loaded.has_value());
  checkSameWorld(from, to, living);

  SECTION("what was destroyed stays invalid") {
    size_t seen = 0;
    to.each<Position>([&](const Position &) { ++seen; });
    CHECK(seen == living.size());
  }
  SECTION("the loaded world goes on: handles in components, new entities, destroy") {
    const Entity entity = living[10];
    if (to.contains<Target>(entity)) {
      CHECK(to.valid(std::as_const(to).get<Target>(entity).entity));
    }
    const Entity fresh = to.create();
    CHECK(to.valid(fresh));
    CHECK(std::ranges::find(living, fresh) == living.end());
    to.emplace<Position>(fresh, 5.0f, 5.0f);
    CHECK(std::as_const(to).get<Position>(fresh).x == 5.0f);
    to.destroy(entity);
    CHECK_FALSE(to.valid(entity));
  }
  SECTION("a set of components made after loading gets an area of its own") {
    const Entity fresh = to.create<Position>();
    CHECK(to.valid(fresh));
    CHECK_FALSE(std::ranges::any_of(living, [&](Entity entity) { return entity == fresh; }));
  }
}

TEST_CASE("a named set goes on in its area after loading", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.bytes<Health>("test/health", 1);
  schema.set<Position, Health>("test/unit");
  World from;
  const Entity first = from.create<Position, Health>();
  const Entity second = from.create<Position, Health>();
  const uint32_t page = sc::ecs::indexOf(first) >> sc::ecs::PAGE_BITS;
  REQUIRE(sc::ecs::indexOf(second) >> sc::ecs::PAGE_BITS == page);
  const std::vector<std::byte> image = save(from, schema);

  SECTION("whatever the order of first use, also of the components") {
    World to;
    REQUIRE(loadWorld(to, schema, image).has_value());
    const Entity next = to.create<Health, Position>();
    CHECK(sc::ecs::indexOf(next) >> sc::ecs::PAGE_BITS == page);
    CHECK(next != first);
    CHECK(next != second);
  }
  SECTION("not without a name") {
    SaveSchema plain;
    plain.bytes<Position>("test/position", 1);
    plain.bytes<Health>("test/health", 1);
    World to;
    REQUIRE(loadWorld(to, plain, save(from, plain)).has_value());
    CHECK(sc::ecs::indexOf(to.create<Position, Health>()) >> sc::ecs::PAGE_BITS != page);
  }
  SECTION("a name the schema no longer has is left alone") {
    SaveSchema later;
    later.bytes<Position>("test/position", 1);
    later.bytes<Health>("test/health", 1);
    World to;
    REQUIRE(loadWorld(to, later, image).has_value());
    CHECK(sc::ecs::indexOf(to.create<Position, Health>()) >> sc::ecs::PAGE_BITS != page);
  }
  SECTION("a set that has made nothing is not in a save") {
    SaveSchema more;
    more.bytes<Position>("test/position", 1);
    more.bytes<Health>("test/health", 1);
    more.set<Position, Health>("test/unit");
    more.set<Position>("test/lone");
    World to;
    REQUIRE(loadWorld(to, more, save(from, more)).has_value());
    CHECK(sc::ecs::indexOf(to.create<Position>()) >> sc::ecs::PAGE_BITS != page);
  }
}

TEST_CASE("a schema refuses a set twice", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.set<Position, Health>("test/unit");
  CHECK_THROWS_AS((schema.set<Health, Position>("test/other")), std::logic_error);
  CHECK_THROWS_AS(schema.set<Health>("test/unit"), std::logic_error);
  CHECK_THROWS_AS(schema.set<Health>("test/position"), std::logic_error);
  CHECK_THROWS_AS(schema.set<Health>(""), std::logic_error);
  CHECK_THROWS_AS(schema.bytes<Health>("test/unit", 1), std::logic_error);
}

namespace {

  struct Texture {
    uint64_t key;
  };
  struct Material {
    sc::ecs::ResourceHandle<Texture> texture;
  };

} // namespace

TEST_CASE("a component with a resource saves its key", "[ecs][save]") {
  sc::threading::init();
  std::atomic<int> loads{0};
  sc::ecs::ResourceCache<Texture> textures([&](sc::h64 key) {
    loads.fetch_add(1, std::memory_order_relaxed);
    return Texture{static_cast<uint64_t>(key)};
  });
  SaveSchema schema;
  schema.custom<Material>(
      "test/material", 1,
      [&](const Material &material, sc::ecs::SaveWriter &writer) {
        sc::ecs::putResource(writer, textures, material.texture);
      },
      [&](sc::ecs::SaveReader &reader) { return Material{sc::ecs::getResource(reader, textures)}; });
  const sc::h64 key{1234};
  World from;
  const Entity first = from.create();
  const Entity second = from.create();
  const Entity empty = from.create();
  from.emplace<Material>(first, textures.bind(key));
  from.emplace<Material>(second, from.get<Material>(first).texture);
  from.emplace<Material>(empty);
  std::vector<std::byte> image = save(from, schema);

  sc::ecs::ResourceCache<Texture> later([&](sc::h64 loaded) {
    loads.fetch_add(100, std::memory_order_relaxed);
    return Texture{static_cast<uint64_t>(loaded)};
  });
  SaveSchema schemaLater;
  schemaLater.custom<Material>(
      "test/material", 1,
      [&](const Material &material, sc::ecs::SaveWriter &writer) {
        sc::ecs::putResource(writer, later, material.texture);
      },
      [&](sc::ecs::SaveReader &reader) { return Material{sc::ecs::getResource(reader, later)}; });
  World to;
  REQUIRE(loadWorld(to, schemaLater, image).has_value());
  const auto &loaded = std::as_const(to).get<Material>(first).texture;
  loaded.wait();
  CHECK(loaded->key == static_cast<uint64_t>(key));
  // Bound twice in the save, loaded once, by the cache of the later run.
  CHECK(loads.load() / 100 == 1);
  CHECK(std::as_const(to).get<Material>(second).texture == loaded);
  CHECK_FALSE(std::as_const(to).get<Material>(empty).texture);
}

TEST_CASE("a failure names the component", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  World from;
  from.emplace<Health>(from.create(), 1);
  const std::vector<std::byte> image = save(from, schema);
  World to;
  SECTION("one the schema does not know") {
    const SaveSchema none;
    const auto loaded = loadWorld(to, none, image);
    CHECK(loaded.error() == LoadError::UnknownComponent);
    CHECK(loaded.error().name == "test/health");
  }
  SECTION("one of another version") {
    SaveSchema later;
    later.bytes<Health>("test/health", 2);
    const auto loaded = loadWorld(to, later, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/health");
  }
  SECTION("one a migration failed on") {
    SaveSchema later;
    later.bytes<Health>("test/health", 2).migrate<Health>(1, [](const Health &) -> Health {
      throw std::runtime_error("test");
    });
    const auto loaded = loadWorld(to, later, image);
    CHECK(loaded.error() == LoadError::Damaged);
    CHECK(loaded.error().name == "test/health");
  }
}

TEST_CASE("global values go into a save", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.global<GameClock>("test/clock", 1);
  World from;
  from.setGlobal<GameClock>(12.5);
  const std::vector<std::byte> image = save(from, schema);

  SECTION("and come back") {
    World to;
    REQUIRE(loadWorld(to, schema, image).has_value());
    CHECK(to.global<GameClock>().seconds == 12.5);
  }
  SECTION("assigned to what the world has, which stays where it is") {
    World to;
    const GameClock &place = to.setGlobal<GameClock>(1.0);
    REQUIRE(loadWorld(to, schema, image).has_value());
    CHECK(&to.global<GameClock>() == &place);
    CHECK(place.seconds == 12.5);
  }
  SECTION("a world keeps its own if the save has none") {
    World none;
    const std::vector<std::byte> empty = save(none, schema);
    World to;
    to.setGlobal<GameClock>(1.0);
    REQUIRE(loadWorld(to, schema, empty).has_value());
    CHECK(to.global<GameClock>().seconds == 1.0);
  }
  SECTION("with every snapshot, also SaveCopy::Changed") {
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(from, sc::ecs::SaveCopy::Changed));
    from.global<GameClock>().seconds = 20.0;
    REQUIRE(saver.snapshot(from, sc::ecs::SaveCopy::Changed));
    CHECK(saver.copiedBytes() == 0);
    std::vector<std::byte> second(saver.maxImageBytes());
    second.resize(saver.writeTo(second));
    World to;
    REQUIRE(loadWorld(to, schema, second).has_value());
    CHECK(to.global<GameClock>().seconds == 20.0);
  }
  SECTION("not with a schema that does not name them") {
    const SaveSchema none;
    World to;
    const auto loaded = loadWorld(to, none, image);
    CHECK(loaded.error() == LoadError::UnknownComponent);
    CHECK(loaded.error().name == "test/clock");
  }
  SECTION("left out with dropOnLoad") {
    SaveSchema dropping;
    dropping.dropOnLoad("test/clock");
    World to;
    REQUIRE(loadWorld(to, dropping, image).has_value());
    CHECK(to.tryGlobal<GameClock>() == nullptr);
  }
  SECTION("not of another version") {
    SaveSchema later;
    later.global<GameClock>("test/clock", 2);
    World to;
    const auto loaded = loadWorld(to, later, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/clock");
  }
  SECTION("not of another size") {
    SaveSchema other;
    other.global<Health>("test/clock", 1);
    World to;
    CHECK(loadWorld(to, other, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("read as an older version by functions") {
    SaveSchema later;
    later.global<std::string>(
        "test/clock", 2, [](const std::string &text, sc::ecs::SaveWriter &writer) { writer.putString(text); },
        [](sc::ecs::SaveReader &reader) {
          return reader.version() == 1 ? std::to_string(static_cast<int>(reader.get<GameClock>().seconds * 2))
                                       : reader.getString();
        });
    World to;
    REQUIRE(loadWorld(to, later, image).has_value());
    CHECK(to.global<std::string>() == "25");
    World again;
    REQUIRE(loadWorld(again, later, save(to, later)).has_value());
    CHECK(again.global<std::string>() == "25");
  }
  SECTION("a read function that leaves some of it unread is damage") {
    SaveSchema shorter;
    shorter.global<GameClock>(
        "test/clock", 1, [](const GameClock &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &) { return GameClock{}; });
    World to;
    const auto loaded = loadWorld(to, shorter, image);
    CHECK(loaded.error() == LoadError::Damaged);
    CHECK(loaded.error().name == "test/clock");
  }
  SECTION("a read function that reads past it is damage") {
    SaveSchema past;
    past.global<GameClock>(
        "test/clock", 1, [](const GameClock &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &reader) {
          reader.skip(reader.left() + 1);
          return GameClock{};
        });
    World to;
    CHECK(loadWorld(to, past, image).error() == LoadError::Damaged);
  }
  SECTION("a read function that fails is damage") {
    SaveSchema failing;
    failing.global<GameClock>(
        "test/clock", 1, [](const GameClock &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &) -> GameClock { throw std::runtime_error("test"); });
    World to;
    const auto loaded = loadWorld(to, failing, image);
    CHECK(loaded.error() == LoadError::Damaged);
    CHECK(loaded.error().name == "test/clock");
  }
}

TEST_CASE("a list of entities in a global value loses those left out", "[ecs][save]") {
  sc::threading::init();
  using Squad = std::vector<Entity>;
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.skipEntitiesWith<Temporary>();
  schema.global<Squad>(
      "test/squad", 1, [](const Squad &squad, sc::ecs::SaveWriter &writer) { writer.putEntities(squad); },
      [](sc::ecs::SaveReader &reader) { return reader.getEntities(); });
  World from;
  const Entity kept = from.create();
  from.emplace<Position>(kept, 1.0f, 1.0f);
  const Entity gone = from.create();
  from.emplace<Temporary>(gone);
  from.setGlobal<Squad>(Squad{gone, kept, gone});
  World to;
  REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
  CHECK(to.global<Squad>() == Squad{kept});
}

TEST_CASE("a global value the schema does not name stops a snapshot", "[ecs][save]") {
  SaveSchema schema;
  World world;
  world.setGlobal<GameClock>(1.0);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  CHECK_THROWS_WITH(saver.snapshot(world), Catch::Matchers::ContainsSubstring("GameClock"));
  schema.skipGlobal<GameClock>();
  CHECK(saver.snapshot(world));
}

TEST_CASE("a schema refuses a global value twice", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.global<GameClock>("test/clock", 1);
  schema.skipGlobal<Health>();
  CHECK_THROWS_AS(schema.global<GameClock>("test/other", 1), std::logic_error);
  CHECK_THROWS_AS(schema.global<Target>("test/clock", 1), std::logic_error);
  CHECK_THROWS_AS(schema.global<Target>("test/position", 1), std::logic_error);
  CHECK_THROWS_AS(schema.global<Health>("test/health", 1), std::logic_error);
  CHECK_THROWS_AS(schema.global<Target>("", 1), std::logic_error);
  CHECK_THROWS_AS(schema.skipGlobal<GameClock>(), std::logic_error);
  CHECK_THROWS_AS(schema.dropOnLoad("test/clock"), std::logic_error);
  CHECK_THROWS_AS(schema.bytes<Health>("test/clock", 1), std::logic_error);
}

TEST_CASE("an empty world saves and loads", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World from;
  const std::vector<std::byte> image = save(from, schema);
  World to;
  REQUIRE(loadWorld(to, schema, image).has_value());
  CHECK(to.alive() == 0);
  const Entity entity = to.create();
  CHECK(to.valid(entity));
}

TEST_CASE("a saver takes one snapshot after the other", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World from;
  std::vector<Entity> living = fillWorld(from);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  for (int round = 0; round < 3; ++round) {
    REQUIRE(saver.snapshot(from));
    from.emplace<Position>(from.create(), 1.0f, 2.0f);
    std::vector<std::byte> image(saver.maxImageBytes());
    image.resize(saver.writeTo(image));
    from.get<Position>(living[0]).x = static_cast<float>(round + 1000);
    World to;
    REQUIRE(loadWorld(to, schema, image).has_value());
    // What came after the snapshot is not in it.
    CHECK(to.alive() == from.alive() - 1);
    CHECK(std::as_const(to).get<Position>(living[0]).x == (round == 0 ? 0.0f : static_cast<float>(round + 999)));
  }
  saver.release();
  std::vector<std::byte> image(sizeof(sc::ecs::internal::SaveHeader));
  CHECK_THROWS_AS(saver.writeTo(image), std::logic_error);
}

TEST_CASE("writeTo twice writes the same save", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema = basicSchema();
  schema.skipEntitiesWith<Temporary>();
  World from;
  fillWorld(from);
  from.emplace<Temporary>(from.create());
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(from));
  std::vector<std::byte> first(saver.maxImageBytes());
  first.resize(saver.writeTo(first));
  std::vector<std::byte> second(saver.maxImageBytes());
  second.resize(saver.writeTo(second));
  CHECK(first == second);
}

TEST_CASE("a component with entities the schema does not name stops a snapshot", "[ecs][save]") {
  const SaveSchema schema = basicSchema();
  World world;
  const Entity entity = world.create();
  world.emplace<Unnamed>(entity, 1);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  CHECK_THROWS_WITH(saver.snapshot(world), Catch::Matchers::ContainsSubstring("Unnamed"));

  SECTION("not once they are gone") {
    world.erase<Unnamed>(entity);
    CHECK_NOTHROW(saver.snapshot(world));
  }
}

TEST_CASE("a schema refuses what it has already", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  CHECK_THROWS_AS(schema.bytes<Position>("test/other", 1), std::logic_error);
  CHECK_THROWS_AS(schema.bytes<Health>("test/position", 1), std::logic_error);
  CHECK_THROWS_AS(schema.bytes<Health>("", 1), std::logic_error);
  CHECK_THROWS_AS(schema.skip<Position>(), std::logic_error);
  CHECK_THROWS_AS(schema.dropOnLoad("test/position"), std::logic_error);
}

TEST_CASE("loading into a world that was used throws", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World from;
  fillWorld(from, 10);
  const std::vector<std::byte> image = save(from, schema);
  World used;
  static_cast<void>(used.create());
  CHECK_THROWS_AS(static_cast<void>(loadWorld(used, schema, image)), std::logic_error);
}

TEST_CASE("skip keeps a component out of a save", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema = basicSchema();
  schema.skip<Particle>();
  World from;
  const Entity entity = from.create();
  from.emplace<Position>(entity, 1.0f, 1.0f);
  from.emplace<Particle>(entity, std::string("spark"));
  const std::vector<std::byte> image = save(from, schema);
  World to;
  REQUIRE(loadWorld(to, schema, image).has_value());
  CHECK(to.valid(entity));
  CHECK(to.contains<Position>(entity));
  CHECK_FALSE(to.contains<Particle>(entity));
}

TEST_CASE("skipOn and skipIf keep a component of some entities out", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  auto rules = schema.bytes<Position>("test/position", 1);
  schema.bytes<Npc>("test/npc", 1);
  schema.bytes<Health>("test/health", 1).skipIf([](Entity, const Health &health) { return health.value == 100; });
  rules.skipOn<Npc>();

  World from;
  std::vector<Entity> npcs;
  std::vector<Entity> others;
  for (uint32_t i = 0; i < PAGE_SIZE + 10; ++i) {
    const Entity entity = from.create();
    from.emplace<Position>(entity, 1.0f, 2.0f);
    from.emplace<Health>(entity, i % 2 == 0 ? 100 : 50);
    if (i % 2 == 0) {
      from.emplace<Npc>(entity, 0);
      npcs.push_back(entity);
    } else {
      others.push_back(entity);
    }
  }
  const std::vector<std::byte> image = save(from, schema);
  World to;
  REQUIRE(loadWorld(to, schema, image).has_value());
  for (const Entity entity: npcs) {
    REQUIRE(to.valid(entity));
    REQUIRE(to.contains<Npc>(entity));
    REQUIRE_FALSE(to.contains<Position>(entity));
    REQUIRE_FALSE(to.contains<Health>(entity));
  }
  for (const Entity entity: others) {
    REQUIRE(to.contains<Position>(entity));
    REQUIRE(std::as_const(to).get<Health>(entity).value == 50);
  }
  // The world that was saved heard of none of it.
  CHECK(from.contains<Position>(npcs[0]));
}

TEST_CASE("left out entities are as if destroyed", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.bytes<Target>("test/target", 1);

  const bool byTag = GENERATE(false, true);
  const int way = GENERATE(0, 1);
  std::vector<Entity> gone;
  std::vector<Entity> kept;
  World from;
  for (uint32_t i = 0; i < 200; ++i) {
    const Entity entity = from.create();
    from.emplace<Position>(entity, static_cast<float>(i), 0.0f);
    if (i % 2 == 0) {
      gone.push_back(entity);
    } else {
      kept.push_back(entity);
    }
  }
  if (byTag) {
    schema.skipEntitiesWith<Temporary>();
    for (const Entity entity: gone) {
      from.emplace<Temporary>(entity);
    }
  } else if (way == 0) {
    schema.bytes<Npc>("test/npc", 1);
    schema.skipEntitiesIf<Npc>([](Entity, const Npc &npc) { return npc.important == 0; });
    for (const Entity entity: gone) {
      from.emplace<Npc>(entity, 0);
    }
  } else {
    schema.skipEntitiesIf([&](Entity entity) { return std::ranges::find(gone, entity) != gone.end(); });
  }
  // A handle to one that goes must turn invalid, not point anywhere.
  from.emplace<Target>(kept[0], gone[0]);

  const size_t aliveBefore = from.alive();
  const std::vector<std::byte> image = save(from, schema);
  CHECK(from.alive() == aliveBefore);
  CHECK(from.valid(gone[0]));

  World to;
  REQUIRE(loadWorld(to, schema, image).has_value());
  CHECK(to.alive() == kept.size());
  CHECK(std::ranges::none_of(gone, [&](Entity entity) { return to.valid(entity); }));
  CHECK(std::ranges::all_of(kept, [&](Entity entity) { return to.valid(entity) && to.contains<Position>(entity); }));
  CHECK_FALSE(to.valid(std::as_const(to).get<Target>(kept[0]).entity));

  // Also once its index is handed out again.
  std::vector<Entity> fresh;
  for (size_t i = 0; i < gone.size(); ++i) {
    fresh.push_back(to.create());
  }
  CHECK(std::ranges::none_of(gone, [&](Entity entity) { return to.valid(entity); }));
  CHECK_FALSE(to.contains<Position>(fresh[0]));
}

TEST_CASE("a test function that throws stops the save and leaves the world alone", "[ecs][save]") {
  sc::threading::init();
  World world;
  const Entity entity = world.create();
  world.emplace<Position>(entity, 1.0f, 1.0f);
  const auto thrower = [](auto &&...) -> bool { throw std::runtime_error("test"); };

  SECTION("in the snapshot") {
    SaveSchema schema;
    schema.bytes<Position>("test/position", 1);
    schema.skipEntitiesIf([=](Entity) -> bool { return thrower(); });
    WorldSaver saver{schema, sc::io::defaultCodec()};
    CHECK_THROWS_AS(saver.snapshot(world), std::runtime_error);
  }
  SECTION("while writing") {
    SaveSchema schema;
    schema.bytes<Position>("test/position", 1).skipIf([=](Entity, const Position &) -> bool { return thrower(); });
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(world));
    CHECK_THROWS_AS(static_cast<void>(saver.maxImageBytes()), std::runtime_error);
  }
  CHECK(world.valid(entity));
  CHECK(world.contains<Position>(entity));
}

TEST_CASE("loading with another schema", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World from;
  const std::vector<Entity> living = fillWorld(from, 100);
  const std::vector<std::byte> image = save(from, schema);
  World to;

  SECTION("a component it does not name is an error") {
    SaveSchema other;
    other.bytes<Position>("test/position", 1);
    other.bytes<Health>("test/health", 1);
    other.bytes<Target>("test/target", 1);
    const auto loaded = loadWorld(to, other, image);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error() == LoadError::UnknownComponent);
  }
  SECTION("unless it drops it") {
    SaveSchema other;
    other.bytes<Position>("test/position", 1);
    other.bytes<Health>("test/health", 1);
    other.bytes<Target>("test/target", 1);
    other.dropOnLoad("test/marked");
    REQUIRE(loadWorld(to, other, image).has_value());
    CHECK(to.valid(living[0]));
    CHECK(to.contains<Position>(living[0]));
    CHECK_FALSE(to.contains<Marked>(living[0]));
  }
  SECTION("another version") {
    SaveSchema other;
    other.bytes<Position>("test/position", 2);
    other.bytes<Health>("test/health", 1);
    other.bytes<Target>("test/target", 1);
    other.dropOnLoad("test/marked");
    const auto loaded = loadWorld(to, other, image);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error() == LoadError::ComponentMismatch);
  }
  SECTION("another size") {
    SaveSchema other;
    other.bytes<Health>("test/position", 1);
    other.bytes<Target>("test/health", 1);
    other.bytes<Position>("test/target", 1);
    other.dropOnLoad("test/marked");
    const auto loaded = loadWorld(to, other, image);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error() == LoadError::ComponentMismatch);
  }
  SECTION("a component it names and the save has not is simply not there") {
    SaveSchema other = basicSchema();
    other.bytes<Npc>("test/npc", 1);
    REQUIRE(loadWorld(to, other, image).has_value());
    CHECK_FALSE(to.contains<Npc>(living[0]));
  }
  SECTION("a codec it was not given") {
    const std::array<const sc::io::Codec *, 0> none{};
    const auto loaded = loadWorld(to, schema, image, none);
    REQUIRE_FALSE(loaded.has_value());
    CHECK(loaded.error() == LoadError::UnknownCodec);
  }
}

// Under ASan and UBSan in CI: nothing here may crash or read out of bounds.
TEST_CASE("a damaged save is an error and never a crash", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World from;
  fillWorld(from, PAGE_SIZE + 100);
  const std::vector<std::byte> good = save(from, schema);
  REQUIRE(good.size() > sizeof(sc::ecs::internal::SaveHeader));
  const auto loadOf = [&](std::span<const std::byte> image) {
    World to;
    return loadWorld(to, schema, image);
  };

  SECTION("nothing of it, or too little") {
    CHECK(loadOf({}).error() == LoadError::NotASave);
    CHECK(loadOf(std::span{good}.first(10)).error() == LoadError::NotASave);
  }
  SECTION("not a save") {
    std::vector<std::byte> other = good;
    other[0] ^= std::byte{0xFF};
    CHECK(loadOf(other).error() == LoadError::NotASave);
  }
  SECTION("cut off anywhere") {
    std::mt19937 generator(1); // NOLINT(bugprone-random-generator-seed)
    std::uniform_int_distribution<size_t> at(0, good.size() - 1);
    for (int i = 0; i < 200; ++i) {
      CHECK_FALSE(loadOf(std::span{good}.first(at(generator))).has_value());
    }
  }
  SECTION("longer than it says") {
    std::vector<std::byte> longer = good;
    longer.push_back(std::byte{0});
    CHECK(loadOf(longer).error() == LoadError::Damaged);
  }
  SECTION("every byte of the header") {
    for (size_t at = 8; at < sizeof(sc::ecs::internal::SaveHeader); ++at) {
      std::vector<std::byte> bad = good;
      bad[at] ^= std::byte{0x40};
      CHECK(loadOf(bad).error() == LoadError::Damaged);
    }
  }
  SECTION("bits flipped anywhere") {
    std::mt19937 generator(2); // NOLINT(bugprone-random-generator-seed)
    std::uniform_int_distribution<size_t> at(sizeof(sc::ecs::internal::SaveHeader), good.size() - 1);
    for (int i = 0; i < 300; ++i) {
      std::vector<std::byte> bad = good;
      bad[at(generator)] ^= static_cast<std::byte>(1u << (i % 8));
      CHECK(loadOf(bad).error() == LoadError::Damaged);
    }
  }
}

namespace {

  // A save with a meta block of our making and every checksum right, to get
  // past them to the checks behind: what a file made on purpose looks like.
  struct Forged {
    std::vector<std::byte> frames;
    std::vector<std::byte> meta;
    // What a later build may have in its header behind the fields known here.
    std::vector<std::byte> extra;
    // Instead of the size the header has.
    uint64_t askedHeaderBytes = 0;
    uint64_t headerFlags = 0;

    [[nodiscard]] std::vector<std::byte> image() const {
      using sc::ecs::internal::hashOf;
      using sc::ecs::internal::HEADER_HASHED_FROM;
      const uint64_t headerBytes = sizeof(sc::ecs::internal::SaveHeader) + extra.size();
      sc::ecs::internal::SaveHeader header{
          .magic = sc::ecs::internal::SAVE_MAGIC,
          .headerHash = 0,
          .headerBytes = askedHeaderBytes != 0 ? askedHeaderBytes : headerBytes,
          .flags = headerFlags,
          .format = sc::ecs::internal::FORMAT_VERSION,
          .metaCodec = sc::io::NONE_CODEC_ID,
          .indexBits = sc::ecs::INDEX_BITS,
          .pageBits = sc::ecs::PAGE_BITS,
          .metaOffset = headerBytes + frames.size(),
          .metaPacked = meta.size(),
          .metaRaw = meta.size(),
          .metaHash = hashOf(meta),
          .fileBytes = headerBytes + frames.size() + meta.size(),
          .blocksOffset = headerBytes + frames.size(),
          .blocksBytes = 0,
      };
      std::vector<std::byte> out(sizeof(header));
      std::memcpy(out.data(), &header, sizeof(header));
      out.insert(out.end(), extra.begin(), extra.end());
      const size_t hashed = std::min<size_t>(static_cast<size_t>(header.headerBytes), out.size());
      header.headerHash = hashOf(std::span{out}.subspan(HEADER_HASHED_FROM, hashed - HEADER_HASHED_FROM));
      std::memcpy(out.data(), &header, sizeof(header));
      out.insert(out.end(), frames.begin(), frames.end());
      out.insert(out.end(), meta.begin(), meta.end());
      return out;
    }
  };

  // One page of one area, all of it living but what is in free.
  struct ForgedSave {
    std::vector<uint32_t> free;
    std::vector<uint32_t> frameNumbers{0};
    uint64_t raw = sizeof(Health) * PAGE_SIZE;
    uint64_t offset = sizeof(sc::ecs::internal::SaveHeader);
    uint64_t packed = sizeof(Health) * PAGE_SIZE;
    uint32_t codec = sc::io::NONE_CODEC_ID;
    uint32_t flags = sc::ecs::internal::FRAME_FULL;
    uint64_t valueBytes = sizeof(Health);
    uint64_t pageCountAsked = 1;
    uint64_t globalCount = 0;
    std::vector<std::byte> globals;
    uint64_t setCount = 0;
    std::vector<std::byte> sets;
    uint32_t kind = sc::ecs::internal::KIND_BYTES;
    uint32_t leftOutSection = 0;
    uint32_t twiceSection = 0;
    // Sections of a later build: the id, and its flags 16 bits up.
    std::vector<uint32_t> laterSections;
    std::vector<std::byte> headerExtra;
    uint64_t askedHeaderBytes = 0;
    uint64_t headerFlags = 0;
    std::byte fill{0};
    // Of a frame without FRAME_FULL.
    std::vector<uint64_t> mask;

    [[nodiscard]] std::vector<std::byte> image() const {
      Forged forged;
      forged.extra = headerExtra;
      forged.askedHeaderBytes = askedHeaderBytes;
      forged.headerFlags = headerFlags;
      forged.frames.resize(sizeof(Health) * PAGE_SIZE, fill);
      namespace internal = sc::ecs::internal;
      internal::MetaWriter sections{forged.meta};
      const auto section = [&](uint32_t id, auto &&body) {
        if (id == leftOutSection) {
          return;
        }
        std::vector<std::byte> bytes;
        internal::MetaWriter writer{bytes};
        body(writer);
        for (int times = id == twiceSection ? 2 : 1; times != 0; --times) {
          sections.put<uint32_t>(id);
          sections.put<uint32_t>(internal::SECTION_REQUIRED);
          sections.put<uint64_t>(bytes.size());
          sections.putBytes(bytes);
        }
      };
      section(internal::SECTION_ALLOCATOR, [&](internal::MetaWriter &writer) {
        writer.put<uint64_t>(pageCountAsked);
        writer.put<uint64_t>(1);
        writer.put<uint32_t>(0);
        writer.put<uint16_t>(0);
        const std::vector<uint32_t> generations(PAGE_SIZE, 0);
        writer.putAll<uint32_t>(generations);
        writer.put<uint32_t>(0);
        writer.put<uint32_t>(1);
        writer.put<uint64_t>(free.size());
        writer.putAll<uint32_t>(free);
      });
      section(internal::SECTION_TABLE, [&](internal::MetaWriter &writer) {
        const std::string name = "test/health";
        writer.put<uint64_t>(1);
        writer.put<uint64_t>(name.size());
        writer.putBytes(std::as_bytes(std::span{name}));
        writer.put<uint32_t>(1);
        writer.put<uint32_t>(kind);
        writer.put<uint64_t>(valueBytes);
        writer.put<uint64_t>(0);
      });
      section(internal::SECTION_FRAMES, [&](internal::MetaWriter &writer) {
        writer.put<uint64_t>(frameNumbers.size());
        const uint64_t hash = internal::hashOf(
            std::span{forged.frames}.first(std::min<size_t>(static_cast<size_t>(packed), forged.frames.size())));
        for (const uint32_t number: frameNumbers) {
          writer.put<uint32_t>(0);
          writer.put<uint32_t>(number);
          writer.put<uint32_t>(codec);
          writer.put<uint32_t>(flags);
          writer.put<uint64_t>(offset + headerExtra.size());
          writer.put<uint64_t>(packed);
          writer.put<uint64_t>(raw);
          writer.put<uint64_t>(hash);
          writer.putAll<uint64_t>(mask);
        }
      });
      section(internal::SECTION_GLOBALS, [&](internal::MetaWriter &writer) {
        writer.put<uint64_t>(globalCount);
        writer.putBytes(globals);
      });
      section(internal::SECTION_SETS, [&](internal::MetaWriter &writer) {
        writer.put<uint64_t>(setCount);
        writer.putBytes(sets);
      });
      for (const uint32_t id: laterSections) {
        sections.put<uint32_t>(id & 0xffff);
        sections.put<uint32_t>(id >> 16);
        sections.put<uint64_t>(3);
        sections.putBytes(std::as_bytes(std::span{"abc", 3}));
      }
      return forged.image();
    }
  };

} // namespace

TEST_CASE("a save made on purpose with right checksums is refused", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  const auto loadOf = [&](const ForgedSave &forged) {
    World to;
    return loadWorld(to, schema, forged.image());
  };
  ForgedSave forged;
  REQUIRE(loadOf(forged).has_value());

  SECTION("a page loaded twice") { forged.frameNumbers = {0, 0}; }
  SECTION("a component on a page nobody has") { forged.frameNumbers = {5}; }
  SECTION("a component on a free index") { forged.free = {17}; }
  SECTION("more bytes than the mask has components") { forged.raw += sizeof(Health); }
  SECTION("fewer bytes than the mask has components") { forged.raw -= sizeof(Health); }
  SECTION("a block past the end") { forged.packed = uint64_t{1} << 40; }
  SECTION("a block whose end overflows") { forged.packed = ~uint64_t{0} - 8; }
  SECTION("a block in front of the frames") { forged.offset = 8; }
  SECTION("a flag nobody knows") { forged.flags = 0x80; }
  SECTION("a page count far beyond what is there") { forged.pageCountAsked = uint64_t{1} << 40; }
  CHECK(loadOf(forged).error() == LoadError::Damaged);
}

TEST_CASE("global values in a save made on purpose are refused", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  schema.global<GameClock>("test/clock", 1);
  ForgedSave forged;
  const auto add = [&](uint64_t rawAsked) {
    const std::string name = "test/clock";
    sc::ecs::internal::MetaWriter writer{forged.globals};
    writer.put<uint64_t>(name.size());
    writer.putBytes(std::as_bytes(std::span{name}));
    writer.put<uint32_t>(1);
    writer.put<uint64_t>(rawAsked);
    const GameClock clock{};
    if (rawAsked == sizeof(GameClock)) {
      writer.putBytes(std::as_bytes(std::span{&clock, 1}));
    }
    ++forged.globalCount;
  };
  World to;
  SECTION("the same one twice") {
    add(sizeof(GameClock));
    add(sizeof(GameClock));
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
  SECTION("bytes past the end") {
    add(uint64_t{1} << 40);
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
  SECTION("more of them than there are") {
    forged.globalCount = uint64_t{1} << 40;
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
}

TEST_CASE("sets in a save made on purpose are refused", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  schema.set<Health>("test/set");
  ForgedSave forged;
  const auto add = [&](uint32_t area) {
    const std::string name = "test/set";
    sc::ecs::internal::MetaWriter writer{forged.sets};
    writer.put<uint64_t>(name.size());
    writer.putBytes(std::as_bytes(std::span{name}));
    writer.put<uint32_t>(area);
    ++forged.setCount;
  };
  World to;
  SECTION("an area the state has not") { add(77); }
  SECTION("the common area") { add(0); }
  SECTION("more of them than there are") { forged.setCount = uint64_t{1} << 40; }
  CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
}

TEST_CASE("bytes in a save made on purpose are refused by a custom component", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.custom<Health>(
      "test/health", 2, [](const Health &health, sc::ecs::SaveWriter &writer) { writer.put(health); },
      [](sc::ecs::SaveReader &reader) { return reader.get<Health>(); });
  ForgedSave forged;
  World to;
  REQUIRE(loadWorld(to, schema, forged.image()).has_value());
  World other;
  forged.raw -= sizeof(Health);
  CHECK(loadWorld(other, schema, forged.image()).error() == LoadError::Damaged);
}

TEST_CASE("sections of the meta block", "[ecs][save]") {
  sc::threading::init();
  namespace internal = sc::ecs::internal;
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  ForgedSave forged;
  World to;
  SECTION("one this build does not know is passed over") {
    forged.laterSections = {99};
    CHECK(loadWorld(to, schema, forged.image()).has_value());
  }
  SECTION("unless it is required") {
    forged.laterSections = {99 | (internal::SECTION_REQUIRED << 16)};
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::WrongFormat);
  }
  SECTION("globals and sets may be missing") {
    forged.leftOutSection = GENERATE(internal::SECTION_GLOBALS, internal::SECTION_SETS);
    CHECK(loadWorld(to, schema, forged.image()).has_value());
  }
  SECTION("the others not") {
    forged.leftOutSection =
        GENERATE(internal::SECTION_ALLOCATOR, internal::SECTION_TABLE, internal::SECTION_FRAMES);
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
  SECTION("none twice") {
    forged.twiceSection = GENERATE(internal::SECTION_ALLOCATOR, internal::SECTION_TABLE, internal::SECTION_FRAMES,
                                   internal::SECTION_GLOBALS, internal::SECTION_SETS);
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
  SECTION("bytes over at the end of one") {
    forged.globals.resize(1);
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
}

TEST_CASE("flags in a header this build does not know", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  ForgedSave forged;
  World to;
  SECTION("a save of today has none") {
    World from;
    sc::ecs::internal::SaveHeader header{};
    const std::vector<std::byte> image = save(from, schema);
    std::memcpy(&header, image.data(), sizeof(header));
    CHECK(header.flags == 0);
  }
  SECTION("an upper one is passed over") {
    forged.headerFlags = uint64_t{1} << 40;
    CHECK(loadWorld(to, schema, forged.image()).has_value());
  }
  SECTION("a lower one is refused, by readSaveBlock as well") {
    forged.headerFlags = 1;
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::WrongFormat);
    const auto found = sc::ecs::readSaveBlock(forged.image(), "test/none", [](sc::ecs::SaveReader &) {});
    CHECK(found.error() == LoadError::WrongFormat);
  }
  SECTION("they are under the checksum") {
    std::vector<std::byte> image = forged.image();
    image[offsetof(sc::ecs::internal::SaveHeader, flags)] ^= std::byte{1};
    CHECK(loadWorld(to, schema, image).error() == LoadError::Damaged);
  }
}

TEST_CASE("a header longer than this build knows is passed over", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  ForgedSave forged;
  forged.headerExtra.assign(40, std::byte{0x5a});
  const auto header = sizeof(sc::ecs::internal::SaveHeader);
  World to;

  SECTION("what follows it loads as ever") {
    REQUIRE(loadWorld(to, schema, forged.image()).has_value());
    CHECK(to.alive() == PAGE_SIZE);
    CHECK(std::as_const(to).contains<Health>(sc::ecs::makeEntity(0, 0)));
  }
  SECTION("what it does not know is still under the checksum") {
    std::vector<std::byte> image = forged.image();
    image[header + 3] ^= std::byte{1};
    CHECK(loadWorld(to, schema, image).error() == LoadError::Damaged);
  }
  SECTION("no frame lies in it") {
    forged.offset -= 8;
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
  SECTION("not shorter than the fields known here") {
    forged.askedHeaderBytes = header - 8;
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
  SECTION("not longer than the file") {
    forged.askedHeaderBytes = uint64_t{1} << 40;
    CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
  }
}

TEST_CASE("sizes in a custom frame made on purpose are refused", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.custom<Health>(
      "test/health", 1, [](const Health &, sc::ecs::SaveWriter &) {},
      [](sc::ecs::SaveReader &) { return Health{}; });
  // All zero, a size 0 for each of the components, fills it to the byte.
  ForgedSave forged;
  forged.kind = sc::ecs::internal::KIND_CUSTOM;
  {
    World to;
    REQUIRE(loadWorld(to, schema, forged.image()).has_value());
  }
  SECTION("a size past the end of the frame") { forged.fill = std::byte{0xff}; }
  SECTION("no room for the size of the last one") {
    forged.raw -= 2;
    forged.packed -= 2;
  }
  SECTION("bytes behind the last one") {
    forged.flags = 0;
    forged.mask.assign(sc::ecs::internal::PAGE_WORDS, 0);
    forged.mask[0] = 1;
  }
  World to;
  CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::Damaged);
}

TEST_CASE("a save of a codec not given is refused by frame", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  ForgedSave forged;
  forged.codec = sc::io::FIRST_CUSTOM_CODEC_ID;
  World to;
  CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::UnknownCodec);
}

TEST_CASE("a component size in a save that does not fit is refused", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Health>("test/health", 1);
  ForgedSave forged;
  forged.valueBytes = 8;
  World to;
  CHECK(loadWorld(to, schema, forged.image()).error() == LoadError::ComponentMismatch);
}

namespace {

  using sc::ecs::SaveCopy;

  void trackAll(World &world) {
    world.trackChanges<Position>();
    world.trackChanges<Health>();
    world.trackChanges<Target>();
    world.trackChanges<Marked>();
  }

  std::vector<std::byte> written(WorldSaver &saver) {
    std::vector<std::byte> image(saver.maxImageBytes());
    image.resize(saver.writeTo(image));
    return image;
  }

  // What a fresh saver with SaveCopy::Full makes of the world now.
  std::vector<std::byte> fullImage(World &world, const SaveSchema &schema) {
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(world));
    return written(saver);
  }

} // namespace

TEST_CASE("SaveCopy::Changed writes the same save as SaveCopy::Full", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World world;
  trackAll(world);
  std::vector<Entity> living = fillWorld(world);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  std::mt19937 generator(3); // NOLINT(bugprone-random-generator-seed)

  for (int round = 0; round < 40; ++round) {
    const auto some = [&] { return living[std::uniform_int_distribution<size_t>(0, living.size() - 1)(generator)]; };
    switch (round % 8) {
      case 0:
        world.get<Position>(some()).x = static_cast<float>(round);
        break;
      case 1: {
        const Entity entity = some();
        if (world.contains<Health>(entity)) {
          world.erase<Health>(entity);
        } else {
          world.emplace<Health>(entity, round);
        }
        break;
      }
      case 2: {
        const Entity entity = some();
        world.destroy(entity);
        std::erase(living, entity);
        break;
      }
      case 3: {
        const Entity entity = world.create();
        world.emplace<Position>(entity, 1.0f, static_cast<float>(round));
        living.push_back(entity);
        break;
      }
      case 4:
        world.modify<Position>(some(), [&](Position &position) { position.y = static_cast<float>(round); });
        break;
      case 5:
        world.each<Position>([&](Position &position) { position.x += 1.0f; });
        break;
      case 6:
        world.emplaceOrReplace<Target>(some(), some());
        break;
      default: {
        // The same slot gone and made again, between two snapshots.
        const Entity entity = some();
        if (world.contains<Target>(entity)) {
          world.erase<Target>(entity);
          world.emplace<Target>(entity, entity);
        }
        break;
      }
    }
    if (round % 3 == 0) {
      world.advanceTick();
    }
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copyMatches(world));
    CHECK(written(saver) == fullImage(world, schema));
  }

  World to;
  REQUIRE(loadWorld(to, schema, fullImage(world, schema)).has_value());
  checkSameWorld(world, to, living);
}

TEST_CASE("SaveCopy::Changed copies only what changed", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  World world;
  world.trackChanges<Position>();
  std::vector<Entity> entities;
  for (uint32_t i = 0; i < 2 * PAGE_SIZE; ++i) {
    const Entity entity = world.create();
    world.emplace<Position>(entity, static_cast<float>(i), 0.0f);
    entities.push_back(entity);
  }
  const size_t allBytes = size_t{2} * PAGE_SIZE * sizeof(Position);
  const size_t wordBytes = 64 * sizeof(Position);
  WorldSaver saver{schema, sc::io::defaultCodec()};

  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copiedBytes() == allBytes);
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copiedBytes() == 0);

  SECTION("a write takes its word") {
    world.get<Position>(entities[0]).x = 5.0f;
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == wordBytes);
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == 0);
  }
  SECTION("reading takes nothing") {
    const World &read = world;
    static_cast<void>(read.get<Position>(entities[0]));
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == 0);
  }
  SECTION("a write in two words takes two") {
    world.get<Position>(entities[0]).x = 5.0f;
    world.get<Position>(entities[PAGE_SIZE + 64]).x = 5.0f;
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == 2 * wordBytes);
  }
  SECTION("an erase, which sets no tick, takes its word") {
    world.erase<Position>(entities[0]);
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == wordBytes);
    CHECK(saver.copyMatches(world));
  }
  SECTION("the last of a word erased takes nothing, and the mask is right") {
    for (uint32_t i = 0; i < 64; ++i) {
      world.erase<Position>(entities[i]);
    }
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == 0);
    CHECK(saver.copyMatches(world));
  }
  SECTION("a loop that writes takes all it goes through") {
    world.each<Position>([](Position &) {});
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == allBytes);
  }
  SECTION("SaveCopy::Full takes all of it") {
    REQUIRE(saver.snapshot(world));
    CHECK(saver.copiedBytes() == allBytes);
  }
  SECTION("release takes it back to the start") {
    saver.release();
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == allBytes);
  }
  SECTION("another world takes all of it") {
    World other;
    other.trackChanges<Position>();
    other.emplace<Position>(other.create(), 1.0f, 1.0f);
    REQUIRE(saver.snapshot(other, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == 64 * sizeof(Position));
    CHECK(saver.copyMatches(other));
    CHECK(written(saver) == fullImage(other, schema));
  }
  SECTION("after a test function threw, all of it") {
    SaveSchema throwing;
    throwing.bytes<Position>("test/position", 1);
    throwing.skipEntitiesIf([](Entity) -> bool { throw std::runtime_error("test"); });
    WorldSaver other{throwing, sc::io::defaultCodec()};
    CHECK_THROWS_AS(other.snapshot(world, SaveCopy::Changed), std::runtime_error);
    CHECK_THROWS_AS(other.snapshot(world, SaveCopy::Changed), std::runtime_error);
  }
}

TEST_CASE("SaveCopy::Changed copies a column that does not track all of it", "[ecs][save]") {
  const SaveSchema schema = basicSchema();
  World world;
  const std::vector<Entity> living = fillWorld(world, 100);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  const size_t all = saver.copiedBytes();
  REQUIRE(all != 0);

  world.get<Position>(living[0]).x = 5.0f;
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copiedBytes() == all);
  CHECK(written(saver) == fullImage(world, schema));

  SECTION("and all of it once more when it starts to track") {
    world.trackChanges<Position>();
    world.get<Position>(living[1]).x = 6.0f;
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == all);
    CHECK(written(saver) == fullImage(world, schema));
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() < all);
  }
}

TEST_CASE("SaveCopy::Changed follows pages that come and go", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  World world;
  world.trackChanges<Position>();
  std::vector<Entity> entities;
  for (uint32_t i = 0; i < 3 * PAGE_SIZE; ++i) {
    const Entity entity = world.create();
    world.emplace<Position>(entity, static_cast<float>(i), 0.0f);
    entities.push_back(entity);
  }
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));

  // The page in the middle goes.
  for (uint32_t i = PAGE_SIZE; i < 2 * PAGE_SIZE; ++i) {
    world.erase<Position>(entities[i]);
  }
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copiedBytes() == 0);
  CHECK(saver.copyMatches(world));
  CHECK(written(saver) == fullImage(world, schema));

  // And comes back, with values the buffer never held.
  for (uint32_t i = PAGE_SIZE; i < 2 * PAGE_SIZE; ++i) {
    world.emplace<Position>(entities[i], -1.0f, -1.0f);
  }
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copiedBytes() == PAGE_SIZE * sizeof(Position));
  CHECK(written(saver) == fullImage(world, schema));
}

TEST_CASE("SaveCopy::Changed keeps the rules of the schema", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1).skipOn<Npc>();
  schema.bytes<Npc>("test/npc", 1);
  schema.bytes<Health>("test/health", 1).skipIf([](Entity, const Health &health) { return health.value == 0; });
  schema.skipEntitiesWith<Temporary>();
  World world;
  world.trackChanges<Position>();
  world.trackChanges<Npc>();
  world.trackChanges<Health>();
  std::vector<Entity> entities;
  for (uint32_t i = 0; i < PAGE_SIZE; ++i) {
    const Entity entity = world.create();
    world.emplace<Position>(entity, static_cast<float>(i), 0.0f);
    world.emplace<Health>(entity, static_cast<int32_t>(i % 2));
    if (i % 5 == 0) {
      world.emplace<Npc>(entity, 1);
    }
    entities.push_back(entity);
  }
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(written(saver) == fullImage(world, schema));

  world.get<Health>(entities[0]).value = 1;
  world.emplace<Npc>(entities[1], 1);
  world.emplace<Temporary>(entities[2]);
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(written(saver) == fullImage(world, schema));

  world.erase<Temporary>(entities[2]);
  world.erase<Npc>(entities[1]);
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(written(saver) == fullImage(world, schema));
}

TEST_CASE("a write the ticks do not show is found", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  World world;
  world.trackChanges<Position>();
  const Entity entity = world.create();
  world.emplace<Position>(entity, 1.0f, 1.0f);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copyMatches(world));

  // What a reference kept from before the snapshot does.
  auto &kept = world.get<Position>(entity);
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  kept.x = 2.0f;
  CHECK_FALSE(saver.copyMatches(world));

#ifndef NDEBUG
  CHECK_THROWS_AS(saver.snapshot(world, SaveCopy::Changed), std::logic_error);
#else
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK_FALSE(saver.copyMatches(world));
#endif

  // SaveCopy::Full is right whatever happened.
  REQUIRE(saver.snapshot(world));
  CHECK(saver.copyMatches(world));
}

TEST_CASE("SaveCopy::Changed copies all of it when the last snapshot is too long ago", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  World world;
  world.trackChanges<Position>();
  const Entity entity = world.create();
  world.emplace<Position>(entity, 1.0f, 1.0f);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  const size_t all = saver.copiedBytes();

  SECTION("just before") {
    world.advanceTick((uint32_t{1} << 30) - 2);
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == 0);
  }
  SECTION("from there on") {
    world.advanceTick(uint32_t{1} << 30);
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == all);
  }
  SECTION("across the overflow of the clock") {
    world.advanceTick(uint32_t{3} << 30);
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    world.advanceTick(uint32_t{1} << 29);
    world.advanceTick(uint32_t{1} << 28);
    world.get<Position>(entity).x = 9.0f;
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.copiedBytes() == all);
    CHECK(saver.copyMatches(world));
  }
}

TEST_CASE("SaveCopy::Changed copies all of a new world at the place of the last one", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  WorldSaver saver{schema, sc::io::defaultCodec()};
  // As a game that loads another save into the same place: the clock of the
  // new world starts anew and passes the tick of the last snapshot.
  std::optional<World> world;
  world.emplace();
  trackAll(*world);
  fillWorld(*world);
  world->advanceTick(5000);
  REQUIRE(saver.snapshot(*world, SaveCopy::Changed));

  world.emplace();
  trackAll(*world);
  const std::vector<Entity> living = fillWorld(*world);
  world->get<Position>(living[0]).x = 77.0f;
  world->advanceTick(6000);
  REQUIRE(saver.snapshot(*world, SaveCopy::Changed));
  CHECK(saver.copyMatches(*world));
  CHECK(written(saver) == fullImage(*world, schema));
}

TEST_CASE("SaveCopy::Changed sees what systems and Commands do", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World world;
  trackAll(world);
  const std::vector<Entity> living = fillWorld(world);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));

  SECTION("a system that writes") {
    sc::ecs::Scheduler scheduler;
    scheduler.addParallel<sc::ecs::Query<Position>>([](Position &position) { position.x += 1.0f; });
    scheduler.run(world);
  }
  SECTION("Commands that add and remove") {
    sc::ecs::Scheduler scheduler;
    scheduler.addParallel([](Entity entity, sc::ecs::Commands commands, const Position &position) {
      if (static_cast<uint32_t>(position.x) % 11 == 0) {
        commands.erase<Position>(entity);
      } else if (static_cast<uint32_t>(position.x) % 13 == 0) {
        commands.emplaceOrReplace<Health>(entity, 7);
      } else if (static_cast<uint32_t>(position.x) % 17 == 0) {
        commands.destroy(entity);
      }
    });
    scheduler.run(world);
  }
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copyMatches(world));
  CHECK(written(saver) == fullImage(world, schema));
}

namespace {

  struct Inventory {
    std::string owner;
    std::vector<int32_t> items;
  };

  void writeInventory(const Inventory &inventory, sc::ecs::SaveWriter &writer) {
    writer.putString(inventory.owner);
    writer.put<uint64_t>(inventory.items.size());
    writer.putBytes(std::as_bytes(std::span{inventory.items}));
  }

  Inventory readInventory(sc::ecs::SaveReader &reader) {
    Inventory inventory;
    inventory.owner = reader.getString();
    const auto count = reader.get<uint64_t>();
    const std::span<const std::byte> bytes = reader.getBytes(count * sizeof(int32_t));
    inventory.items.resize(bytes.size() / sizeof(int32_t));
    if (!bytes.empty()) {
      std::memcpy(inventory.items.data(), bytes.data(), bytes.size());
    }
    return inventory;
  }

  // A string too long for the small string optimization: ASan finds it if a
  // component stays behind or goes twice.
  std::string ownerOf(uint32_t i) { return std::string(64, 'x') + std::to_string(i); }

  std::vector<Entity> fillInventories(World &world, uint32_t count) {
    std::vector<Entity> entities;
    for (uint32_t i = 0; i < count; ++i) {
      const Entity entity = world.create();
      entities.push_back(entity);
      if (i % 3 != 2) {
        world.emplace<Inventory>(entity, ownerOf(i), std::vector<int32_t>(i % 7, static_cast<int32_t>(i)));
      }
    }
    return entities;
  }

  void checkInventories(World &to, std::span<const Entity> entities) {
    bool same = true;
    for (uint32_t i = 0; i < entities.size(); ++i) {
      same = same && to.contains<Inventory>(entities[i]) == (i % 3 != 2);
      if (i % 3 != 2) {
        const Inventory &inventory = std::as_const(to).get<Inventory>(entities[i]);
        same = same && inventory.owner == ownerOf(i) && inventory.items.size() == i % 7;
      }
    }
    CHECK(same);
  }

} // namespace

TEST_CASE("a custom component comes back through its functions", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.custom<Inventory>("test/inventory", 1, writeInventory, readInventory);
  World from;
  const std::vector<Entity> entities = fillInventories(from, (2 * PAGE_SIZE) + 50);
  const std::vector<std::byte> image = save(from, schema);
  World to;
  REQUIRE(loadWorld(to, schema, image).has_value());
  checkInventories(to, entities);
}

TEST_CASE("a full page of a custom component", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.custom<Inventory>("test/inventory", 1, writeInventory, readInventory);
  World from;
  std::vector<Entity> entities;
  for (uint32_t i = 0; i < PAGE_SIZE; ++i) {
    const Entity entity = from.create();
    from.emplace<Inventory>(entity, ownerOf(i), std::vector<int32_t>{});
    entities.push_back(entity);
  }
  World to;
  REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
  CHECK(std::as_const(to).get<Inventory>(entities[PAGE_SIZE - 1]).owner == ownerOf(PAGE_SIZE - 1));
}

TEST_CASE("a custom component goes with SaveCopy::Changed and the rules", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.custom<Inventory>("test/inventory", 1, writeInventory, readInventory).skipOn<Npc>();
  schema.bytes<Npc>("test/npc", 1);
  schema.skipEntitiesWith<Temporary>();
  World world;
  world.trackChanges<Inventory>();
  world.trackChanges<Npc>();
  const std::vector<Entity> entities = fillInventories(world, 300);
  world.emplace<Npc>(entities[0], 1);
  world.emplace<Temporary>(entities[1]);

  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(written(saver) == fullImage(world, schema));
  // It is written anew every time, seen through the ticks or not.
  world.get<Inventory>(entities[3]).owner = "changed";
  REQUIRE(saver.snapshot(world, SaveCopy::Changed));
  CHECK(saver.copiedBytes() != 0);
  CHECK(written(saver) == fullImage(world, schema));

  World to;
  REQUIRE(loadWorld(to, schema, fullImage(world, schema)).has_value());
  CHECK_FALSE(to.contains<Inventory>(entities[0]));
  CHECK(to.contains<Npc>(entities[0]));
  CHECK_FALSE(to.valid(entities[1]));
  CHECK(std::as_const(to).get<Inventory>(entities[3]).owner == "changed");
}

TEST_CASE("a schema refuses what a custom component cannot do", "[ecs][save]") {
  SaveSchema schema;
  auto rules = schema.custom<Inventory>("test/inventory", 1, writeInventory, readInventory);
  CHECK_THROWS_AS(rules.skipIf([](Entity, const Inventory &) { return true; }), std::logic_error);
  CHECK_THROWS_AS(schema.custom<Inventory>("test/other", 1, writeInventory, readInventory), std::logic_error);
}

TEST_CASE("a read function that fails is damage, with nothing left behind", "[ecs][save]") {
  sc::threading::init();
  SaveSchema good;
  good.custom<Inventory>("test/inventory", 1, writeInventory, readInventory);
  World from;
  fillInventories(from, 300);
  const std::vector<std::byte> image = save(from, good);
  World to;

  SECTION("reads past the end") {
    SaveSchema schema;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, [](sc::ecs::SaveReader &reader) {
      Inventory inventory = readInventory(reader);
      static_cast<void>(reader.getBytes(uint64_t{1} << 40));
      return inventory;
    });
    CHECK(loadWorld(to, schema, image).error() == LoadError::Damaged);
  }
  SECTION("leaves bytes over") {
    SaveSchema schema;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, [](sc::ecs::SaveReader &reader) {
      Inventory inventory;
      inventory.owner = reader.getString();
      return inventory;
    });
    CHECK(loadWorld(to, schema, image).error() == LoadError::Damaged);
  }
  SECTION("reads on into the next component, which is there in the file") {
    SaveSchema schema;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, [](sc::ecs::SaveReader &reader) {
      Inventory inventory = readInventory(reader);
      CHECK(reader.left() == 0);
      static_cast<void>(reader.get<uint8_t>());
      return inventory;
    });
    CHECK(loadWorld(to, schema, image, sc::io::builtInCodecs(), 0).error() == LoadError::Damaged);
  }
  SECTION("throws") {
    SaveSchema schema;
    int calls = 0;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, [&calls](sc::ecs::SaveReader &reader) {
      if (++calls == 50) {
        throw std::runtime_error("test");
      }
      return readInventory(reader);
    });
    CHECK(loadWorld(to, schema, image, sc::io::builtInCodecs(), 0).error() == LoadError::Damaged);
  }
  // Nothing made stays: the column has no component of the page.
  if (const auto *const column = to.findColumn<Inventory>()) {
    CHECK_FALSE(column->hasComponents());
  }
}

TEST_CASE("a failure finds the one component a read function reads wrong", "[ecs][save]") {
  sc::threading::init();
  // Among thousands, the one that writes more than read takes.
  SaveSchema schema;
  schema.custom<Health>(
      "test/health", 1,
      [](const Health &health, sc::ecs::SaveWriter &writer) {
        writer.put(health.value);
        if (health.value == 7000) {
          writer.put<uint16_t>(1);
        }
      },
      [](sc::ecs::SaveReader &reader) { return Health{reader.get<int32_t>()}; });
  World from;
  Entity wrong{};
  for (int32_t i = 0; i < 10000; ++i) {
    const Entity entity = from.create();
    from.emplace<Health>(entity, i);
    if (i == 7000) {
      wrong = entity;
    }
  }
  World to;
  const auto loaded = loadWorld(to, schema, save(from, schema));
  CHECK(loaded.error() == LoadError::Damaged);
  CHECK(loaded.error().name == "test/health");
  CHECK(loaded.error().index == sc::ecs::indexOf(wrong));
  CHECK(loaded.error().unread == sizeof(uint16_t));
}

TEST_CASE("a read function says with skip what it passes over", "[ecs][save]") {
  sc::threading::init();
  SaveSchema good;
  good.custom<Inventory>("test/inventory", 1, writeInventory, readInventory);
  World from;
  fillInventories(from, 300);
  const std::vector<std::byte> image = save(from, good);

  SECTION("all that is left") {
    SaveSchema schema;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, [](sc::ecs::SaveReader &reader) {
      Inventory inventory{.owner = reader.getString(), .items = {}};
      reader.skip(reader.left());
      return inventory;
    });
    World to;
    CHECK(loadWorld(to, schema, image).has_value());
  }
  SECTION("not past the end") {
    SaveSchema schema;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, [](sc::ecs::SaveReader &reader) {
      reader.skip(reader.left() + 1);
      return Inventory{};
    });
    World to;
    CHECK(loadWorld(to, schema, image).error() == LoadError::Damaged);
  }
}

TEST_CASE("a reader says no to sizes past its end", "[ecs][save]") {
  sc::threading::init();
  SaveSchema writing;
  writing.custom<Inventory>(
      "test/inventory", 1, [](const Inventory &, sc::ecs::SaveWriter &writer) { writer.put<uint64_t>(~uint64_t{0}); },
      readInventory);
  World from;
  from.emplace<Inventory>(from.create(), ownerOf(1), std::vector<int32_t>{});
  const std::vector<std::byte> image = save(from, writing);

  const auto loaded = [&](auto read) {
    SaveSchema schema;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, std::move(read));
    World to;
    return loadWorld(to, schema, image);
  };
  CHECK(loaded(readInventory).error() == LoadError::Damaged);
  CHECK(loaded([](sc::ecs::SaveReader &reader) {
          Inventory inventory;
          inventory.owner = reader.getString();
          return inventory;
        }).error() == LoadError::Damaged);
  CHECK(loaded([](sc::ecs::SaveReader &reader) {
          static_cast<void>(reader.getEntities());
          return Inventory{};
        }).error() == LoadError::Damaged);
}

TEST_CASE("a custom component reads older versions itself", "[ecs][save]") {
  sc::threading::init();
  SaveSchema older;
  older.custom<Inventory>(
      "test/inventory", 1,
      [](const Inventory &inventory, sc::ecs::SaveWriter &writer) { writer.putString(inventory.owner); },
      [](sc::ecs::SaveReader &reader) { return Inventory{.owner = reader.getString(), .items = {}}; });
  World from;
  const Entity entity = from.create();
  from.emplace<Inventory>(entity, ownerOf(9), std::vector<int32_t>{});
  const std::vector<std::byte> image = save(from, older);

  SECTION("an older one") {
    SaveSchema newer;
    newer.custom<Inventory>("test/inventory", 2, writeInventory, [](sc::ecs::SaveReader &reader) {
      return reader.version() == 1 ? Inventory{.owner = reader.getString(), .items = {7}} : readInventory(reader);
    });
    World to;
    REQUIRE(loadWorld(to, newer, image).has_value());
    CHECK(std::as_const(to).get<Inventory>(entity).owner == ownerOf(9));
    CHECK(std::as_const(to).get<Inventory>(entity).items == std::vector<int32_t>{7});
  }
  SECTION("not a newer one") {
    SaveSchema oldest;
    oldest.custom<Inventory>("test/inventory", 0, writeInventory, readInventory);
    World to;
    CHECK(loadWorld(to, oldest, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("not one that was bytes") {
    SaveSchema bytes;
    bytes.bytes<Health>("test/inventory", 1);
    World to;
    CHECK(loadWorld(to, bytes, image).error() == LoadError::ComponentMismatch);
  }
}

namespace {

  struct OldPosition {
    float x;
    float y;
  };
  struct OlderPosition {
    double x;
  };
  struct NewPosition {
    float x;
    float y;
    float z;
  };

} // namespace

TEST_CASE("a component saved as bytes migrates from older layouts", "[ecs][save]") {
  sc::threading::init();
  SaveSchema old;
  old.bytes<OldPosition>("test/position", 1);
  const uint32_t count = GENERATE(uint32_t{100}, PAGE_SIZE, (2 * PAGE_SIZE) + 3);
  World from;
  std::vector<Entity> entities;
  for (uint32_t i = 0; i < count; ++i) {
    const Entity entity = from.create();
    from.emplace<OldPosition>(entity, static_cast<float>(i), 2.0f);
    entities.push_back(entity);
  }
  const std::vector<std::byte> image = save(from, old);
  World to;

  SECTION("through its function") {
    SaveSchema now;
    now.bytes<NewPosition>("test/position", 3)
        .migrate<OlderPosition>(0,
                                [](const OlderPosition &position) {
                                  return NewPosition{.x = static_cast<float>(position.x), .y = 0.0f, .z = 0.0f};
                                })
        .migrate<OldPosition>(
            1, [](const OldPosition &position) { return NewPosition{.x = position.x, .y = position.y, .z = 9.0f}; });
    REQUIRE(loadWorld(to, now, image).has_value());
    bool same = true;
    for (uint32_t i = 0; i < count; ++i) {
      const NewPosition &position = std::as_const(to).get<NewPosition>(entities[i]);
      same = same && position.x == static_cast<float>(i) && position.y == 2.0f && position.z == 9.0f;
    }
    CHECK(same);
    // And it is in the current layout from then on.
    World again;
    REQUIRE(loadWorld(again, now, save(to, now)).has_value());
    CHECK(std::as_const(again).get<NewPosition>(entities[0]).z == 9.0f);
  }
  SECTION("not without one") {
    SaveSchema now;
    now.bytes<NewPosition>("test/position", 3);
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("not from a version it does not name") {
    SaveSchema now;
    now.bytes<NewPosition>("test/position", 3).migrate<OldPosition>(2, [](const OldPosition &) {
      return NewPosition{};
    });
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("not when the size is not what it says") {
    SaveSchema now;
    now.bytes<NewPosition>("test/position", 3).migrate<Health>(1, [](const Health &) { return NewPosition{}; });
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("to a component without members") {
    SaveSchema now;
    int calls = 0;
    now.bytes<Marked>("test/position", 3).migrate<OldPosition>(1, [&](const OldPosition &) {
      ++calls;
      return Marked{};
    });
    // On several threads at once otherwise.
    REQUIRE(loadWorld(to, now, image, sc::io::builtInCodecs(), 0).has_value());
    CHECK(calls == static_cast<int>(count));
    CHECK(to.contains<Marked>(entities[0]));
  }
  SECTION("a function that throws is damage, with nothing left behind") {
    SaveSchema now;
    now.bytes<NewPosition>("test/position", 3).migrate<OldPosition>(1, [](const OldPosition &) -> NewPosition {
      throw std::runtime_error("test");
    });
    CHECK(loadWorld(to, now, image).error() == LoadError::Damaged);
    CHECK_FALSE(to.column<NewPosition>().hasComponents());
  }
  SECTION("a function out of memory says so") {
    SaveSchema now;
    now.bytes<NewPosition>("test/position", 3).migrate<OldPosition>(1, [](const OldPosition &) -> NewPosition {
      throw std::bad_alloc{};
    });
    CHECK(loadWorld(to, now, image).error() == LoadError::OutOfMemory);
    CHECK_FALSE(to.column<NewPosition>().hasComponents());
  }
}

namespace {

  struct NamedPosition {
    float x = 0.0f;
    std::string name;
  };

  SaveSchema namedSchema(uint32_t version) {
    SaveSchema schema;
    schema.custom<NamedPosition>(
        "test/position", version,
        [](const NamedPosition &position, sc::ecs::SaveWriter &writer) {
          writer.put(position.x);
          writer.putString(position.name);
        },
        [](sc::ecs::SaveReader &reader) {
          if (reader.version() == 1) {
            return NamedPosition{.x = reader.get<OldPosition>().x, .name = "old"};
          }
          const auto x = reader.get<float>();
          return NamedPosition{.x = x, .name = reader.getString()};
        });
    return schema;
  }

} // namespace

TEST_CASE("a custom component takes over from bytes", "[ecs][save]") {
  sc::threading::init();
  SaveSchema old;
  old.bytes<OldPosition>("test/position", 1);
  // A page with holes and full pages.
  const uint32_t count = GENERATE(uint32_t{100}, PAGE_SIZE, (2 * PAGE_SIZE) + 3);
  World from;
  std::vector<Entity> entities;
  for (uint32_t i = 0; i < count; ++i) {
    const Entity entity = from.create();
    from.emplace<OldPosition>(entity, static_cast<float>(i), 2.0f);
    entities.push_back(entity);
  }
  const std::vector<std::byte> image = save(from, old);
  World to;

  SECTION("through its read function, every component in its place") {
    const SaveSchema now = namedSchema(2);
    REQUIRE(loadWorld(to, now, image).has_value());
    bool same = true;
    for (uint32_t i = 0; i < count; ++i) {
      const NamedPosition &position = std::as_const(to).get<NamedPosition>(entities[i]);
      same = same && position.x == static_cast<float>(i) && position.name == "old";
    }
    CHECK(same);
    // And it is in the custom layout from then on.
    World again;
    REQUIRE(loadWorld(again, now, save(to, now)).has_value());
    CHECK(std::as_const(again).get<NamedPosition>(entities[0]).name == "old");
  }
  SECTION("not with the same version, which read would take for its own") {
    const auto loaded = loadWorld(to, namedSchema(1), image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/position");
  }
  SECTION("a section is one component: reading more is damage") {
    SaveSchema wrong;
    wrong.custom<NamedPosition>(
        "test/position", 2, [](const NamedPosition &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &reader) { return NamedPosition{.x = reader.get<NewPosition>().x, .name = {}}; });
    const auto loaded = loadWorld(to, wrong, image);
    CHECK(loaded.error() == LoadError::Damaged);
    CHECK(loaded.error().name == "test/position");
  }
  SECTION("a section is one component: reading less is damage") {
    SaveSchema shorter;
    shorter.custom<NamedPosition>(
        "test/position", 2, [](const NamedPosition &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &reader) { return NamedPosition{.x = reader.get<float>(), .name = {}}; });
    const auto loaded = loadWorld(to, shorter, image);
    CHECK(loaded.error() == LoadError::Damaged);
    CHECK(loaded.error().name == "test/position");
    CHECK(loaded.error().unread == sizeof(float));
  }
}

TEST_CASE("a custom component takes over from a tag", "[ecs][save]") {
  sc::threading::init();
  SaveSchema old;
  old.bytes<Marked>("test/position", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<Marked>(entity);
  // A tag leaves nothing to read.
  SaveSchema now;
  now.custom<NamedPosition>(
      "test/position", 2, [](const NamedPosition &, sc::ecs::SaveWriter &) {},
      [](sc::ecs::SaveReader &) { return NamedPosition{.x = 1.0f, .name = "was a tag"}; });
  World to;
  REQUIRE(loadWorld(to, now, save(from, old)).has_value());
  CHECK(std::as_const(to).get<NamedPosition>(entity).name == "was a tag");
}

TEST_CASE("a schema refuses a migration from the current version or of a custom component", "[ecs][save]") {
  SaveSchema schema;
  auto bytes = schema.bytes<NewPosition>("test/position", 3);
  CHECK_THROWS_AS(bytes.migrate<OldPosition>(3, [](const OldPosition &) { return NewPosition{}; }), std::logic_error);
}

namespace {

  struct Weapon {};

  SaveSchema relationSchema() {
    SaveSchema schema;
    sc::ecs::saveRelation<Weapon>(schema, "test/weapon", 1);
    schema.bytes<Marked>("test/marked", 1);
    return schema;
  }

  using Holder = sc::ecs::Relation<Weapon>;
  using Holds = sc::ecs::Related<Weapon>;

  std::vector<Entity> sourcesOf(const World &world, Entity target) { return world.get<Holds>(target).sources; }

} // namespace

TEST_CASE("a relation comes back with its lists in their order", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = relationSchema();
  World from;
  sc::ecs::relate<Weapon>(from, sc::ecs::Cascade::Destroy);
  const Entity owner = from.create();
  std::vector<Entity> weapons;
  for (int i = 0; i < 20; ++i) {
    weapons.push_back(from.create());
    from.emplace<Holder>(weapons.back(), owner);
  }
  // Not in the order of the indices any more.
  from.destroy(weapons[3]);
  weapons.erase(weapons.begin() + 3);
  const Entity late = from.create();
  from.emplace<Holder>(late, owner);
  weapons.push_back(late);
  REQUIRE(sourcesOf(from, owner) == weapons);

  World to;
  const bool relatedFirst = GENERATE(true, false);
  if (relatedFirst) {
    sc::ecs::relate<Weapon>(to, sc::ecs::Cascade::Destroy);
  }
  REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
  if (!relatedFirst) {
    sc::ecs::relate<Weapon>(to, sc::ecs::Cascade::Destroy);
  }
  // No hook ran: it would have written every source a second time.
  CHECK(sourcesOf(to, owner) == weapons);
  CHECK(std::as_const(to).get<Holder>(weapons[0]).target == owner);

  // The hooks go on from there.
  const Entity another = to.create();
  to.emplace<Holder>(another, owner);
  CHECK(sourcesOf(to, owner).back() == another);
  to.destroy(weapons[0]);
  CHECK(sourcesOf(to, owner).front() == weapons[1]);
  to.destroy(owner);
  CHECK_FALSE(to.valid(another));
  CHECK_FALSE(to.valid(weapons[1]));
}

TEST_CASE("relate alone asks nothing of a schema", "[ecs][save]") {
  const SaveSchema schema;
  World world;
  sc::ecs::relate<Weapon>(world, sc::ecs::Cascade::Destroy);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  CHECK(saver.snapshot(world));
}

TEST_CASE("a relation of entities that are left out", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema = relationSchema();
  schema.skipEntitiesWith<Temporary>();
  World from;
  sc::ecs::relate<Weapon>(from, sc::ecs::Cascade::Destroy);
  const Entity owner = from.create();
  const Entity kept = from.create();
  const Entity left = from.create();
  const Entity after = from.create();
  from.emplace<Holder>(kept, owner);
  from.emplace<Holder>(left, owner);
  from.emplace<Holder>(after, owner);

  SECTION("a source goes out of the list of its target") {
    from.emplace<Temporary>(left);
    World to;
    sc::ecs::relate<Weapon>(to, sc::ecs::Cascade::Destroy);
    REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
    CHECK_FALSE(to.valid(left));
    CHECK(sourcesOf(to, owner) == std::vector<Entity>{kept, after});
    CHECK(sourcesOf(from, owner).size() == 3);
  }
  SECTION("all sources gone leaves an empty list, as erasing them does") {
    from.emplace<Temporary>(kept);
    from.emplace<Temporary>(left);
    from.emplace<Temporary>(after);
    World to;
    REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
    CHECK(sourcesOf(to, owner).empty());
  }
  SECTION("a target gone leaves its sources without the relation, cascade or not") {
    from.emplace<Temporary>(owner);
    World to;
    sc::ecs::relate<Weapon>(to, sc::ecs::Cascade::Destroy);
    REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
    CHECK_FALSE(to.valid(owner));
    CHECK(to.alive() == 3);
    CHECK(to.valid(kept));
    CHECK_FALSE(to.contains<Holder>(kept));
    // Still with the relation in the world that was saved.
    CHECK(from.contains<Holder>(kept));
  }
  SECTION("the same with SaveCopy::Changed") {
    from.trackChanges<Marked>();
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(from, SaveCopy::Changed));
    CHECK(written(saver) == fullImage(from, schema));
    from.emplace<Temporary>(left);
    REQUIRE(saver.snapshot(from, SaveCopy::Changed));
    CHECK(written(saver) == fullImage(from, schema));
  }
}

TEST_CASE("skipIfGone for a handle of ones own", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Target>("test/target", 1).skipIfGone([](const Target &target) { return target.entity; });
  schema.skipEntitiesWith<Temporary>();
  World from;
  const Entity going = from.create();
  const Entity staying = from.create();
  from.emplace<Temporary>(going);
  const Entity first = from.create();
  const Entity second = from.create();
  from.emplace<Target>(first, going);
  from.emplace<Target>(second, staying);
  World to;
  REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
  CHECK_FALSE(to.contains<Target>(first));
  CHECK(std::as_const(to).get<Target>(second).entity == staying);
}

namespace {

  struct SaveDir {
    std::filesystem::path path;

    SaveDir() :
        path(std::filesystem::temp_directory_path() /
             ("sc_save_test_" + std::to_string(reinterpret_cast<uintptr_t>(this)))) {
      std::filesystem::create_directories(path);
    }
    ~SaveDir() {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
    SaveDir(const SaveDir &) = delete;
    SaveDir &operator=(const SaveDir &) = delete;
  };

  std::vector<std::byte> fileBytes(const std::filesystem::path &path) {
    std::vector<std::byte> bytes(std::filesystem::file_size(path));
    std::ifstream in(path, std::ios::binary);
    in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
  }

} // namespace

TEST_CASE("writeFile makes the same save as writeTo", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  const SaveDir directory;
  const std::filesystem::path path = directory.path / "world.sav";
  World from;
  fillWorld(from);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(from));
  const auto size = saver.writeFile(path);
  REQUIRE(size.has_value());
  CHECK(*size == std::filesystem::file_size(path));
  CHECK(fileBytes(path) == written(saver));
}

TEST_CASE("write puts a save into a file while the game goes on", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  const SaveDir directory;
  const std::filesystem::path path = directory.path / "world.sav";
  World from;
  const std::vector<Entity> living = fillWorld(from);
  const float before = std::as_const(from).get<Position>(living[0]).x;

  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(from));
  auto task = saver.write(path);
  // What the game does from here on is not in that save.
  from.get<Position>(living[0]).x = before + 100.0f;
  const auto result = task.get();
  REQUIRE(result.has_value());
  saver.waitUntilWritten();
  CHECK_FALSE(saver.writing());

  sc::io::FileReader files;
  bool loaded = false;
  files.read(path.string(), [&](sc::io::FileResult file) {
    REQUIRE(file.has_value());
    CHECK(file->size == *result);
    World to;
    REQUIRE(loadWorld(to, schema, file->bytes()).has_value());
    CHECK(std::as_const(to).get<Position>(living[0]).x == before);
    loaded = true;
  });
  while (files.pending() != 0) {
    files.wait();
  }
  CHECK(loaded);
}

TEST_CASE("release waits for a write on its way", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  const SaveDir directory;
  const std::filesystem::path path = directory.path / "world.sav";
  World from;
  const std::vector<Entity> living = fillWorld(from, 100 * PAGE_SIZE);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(from));
  auto task = saver.write(path);
  saver.release();
  CHECK_FALSE(saver.writing());
  REQUIRE(task.get().has_value());
  World to;
  REQUIRE(loadWorld(to, schema, fileBytes(path)).has_value());
  checkSameWorld(from, to, living);
}

TEST_CASE("copyMatches says no without a copy", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  const SaveDir directory;
  World world;
  fillWorld(world);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  CHECK_FALSE(saver.copyMatches(world));

  SECTION("after saveNow, which reads the columns themselves") {
    REQUIRE(saver.saveNow(world, directory.path / "world.sav").has_value());
    CHECK_FALSE(saver.copyMatches(world));
  }
  SECTION("after release") {
    REQUIRE(saver.snapshot(world));
    CHECK(saver.copyMatches(world));
    saver.release();
    CHECK_FALSE(saver.copyMatches(world));
  }
}

TEST_CASE("a write job counts as on its way from the call on", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  const SaveDir directory;
  const std::filesystem::path path = directory.path / "world.sav";
  World from;
  const std::vector<Entity> living = fillWorld(from);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(from));

  SECTION("until it has run") {
    auto job = saver.writeJob(path);
    CHECK(saver.writing());
    CHECK_FALSE(saver.snapshot(from));
    CHECK_THROWS_AS(static_cast<void>(saver.writeJob(path)), std::logic_error);
    CHECK_THROWS_AS(static_cast<void>(saver.writeFile(path)), std::logic_error);
    REQUIRE(job().has_value());
    CHECK_FALSE(saver.writing());
    World to;
    REQUIRE(loadWorld(to, schema, fileBytes(path)).has_value());
    checkSameWorld(from, to, living);
  }
  SECTION("until it is gone") {
    { auto job = saver.writeJob(path); }
    CHECK_FALSE(saver.writing());
    CHECK_FALSE(std::filesystem::exists(path));
  }
  SECTION("through Tasks, with the result at a schedule point") {
    bool spawned = false;
    std::optional<bool> written;
    sc::ecs::Scheduler scheduler;
    scheduler.add([&](sc::ecs::Tasks tasks) {
      if (!std::exchange(spawned, true)) {
        static_cast<void>(tasks.spawn(saver.writeJob(path),
                                      [&](std::expected<size_t, std::error_code> result, sc::ecs::Commands) {
                                        written = result.has_value();
                                      }));
      }
    });
    while (!written) {
      scheduler.run(from);
    }
    CHECK(*written);
    CHECK_FALSE(saver.writing());
    World to;
    REQUIRE(loadWorld(to, schema, fileBytes(path)).has_value());
    checkSameWorld(from, to, living);
  }
}

TEST_CASE("snapshot waits its turn while write is on its way", "[ecs][save]") {
  sc::threading::init();
  std::latch started{1};
  std::latch goOn{1};
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1).skipIf([&](Entity, const Position &) {
    started.count_down();
    goOn.wait();
    return false;
  });
  const SaveDir directory;
  World world;
  const Entity entity = world.create();
  world.emplace<Position>(entity, 1.0f, 2.0f);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world));
  auto task = saver.write(directory.path / "world.sav");
  started.wait();

  CHECK(saver.writing());
  world.get<Position>(entity).x = 9.0f;
  CHECK_FALSE(saver.snapshot(world));
  CHECK_THROWS_AS(saver.write(directory.path / "other.sav"), std::logic_error);

  goOn.count_down();
  REQUIRE(task.get().has_value());
  saver.waitUntilWritten();
  CHECK(saver.snapshot(world));
}

TEST_CASE("a write that is dropped before it ran does not hold the saver up", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  const SaveDir directory;
  World world;
  fillWorld(world, 10);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world));
  // Every thread of the lane is busy, so it stays in the queue.
  const size_t threads = sc::threading::backgroundThreadCount();
  std::latch running{static_cast<std::ptrdiff_t>(threads)};
  std::latch goOn{1};
  std::vector<sc::threading::BackgroundTask<void>> blockers;
  for (size_t i = 0; i < threads; ++i) {
    blockers.push_back(sc::threading::spawn([&] {
      running.count_down();
      goOn.wait();
    }));
  }
  running.wait();
  {
    auto task = saver.write(directory.path / "world.sav");
    CHECK(saver.writing());
    task.cancel();
  }
  goOn.count_down();
  for (auto &blocker: blockers) {
    blocker.wait();
  }
  saver.waitUntilWritten();
  CHECK_FALSE(saver.writing());
  CHECK_FALSE(std::filesystem::exists(directory.path / "world.sav"));
}

TEST_CASE("an error on the way to the file comes back and leaves the old one", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  const SaveDir directory;
  World world;
  fillWorld(world, 10);
  WorldSaver saver{schema, sc::io::defaultCodec()};
  REQUIRE(saver.snapshot(world));
  SECTION("write") {
    auto task = saver.write(directory.path / "none" / "world.sav");
    CHECK_FALSE(task.get().has_value());
  }
  SECTION("writeFile") { CHECK_FALSE(saver.writeFile(directory.path / "none" / "world.sav").has_value()); }
  SECTION("saveNow") { CHECK_FALSE(saver.saveNow(world, directory.path / "none" / "world.sav").has_value()); }
  saver.waitUntilWritten();
  CHECK_FALSE(saver.writing());
}

TEST_CASE("saveNow saves the world on all threads", "[ecs][save]") {
  sc::threading::init();
  const SaveDir directory;
  const std::filesystem::path path = directory.path / "world.sav";

  SECTION("what comes back is the same") {
    const auto place = GENERATE(Catch::Generators::range(size_t{0}, sc::io::builtInCodecs().size()));
    const SaveSchema schema = basicSchema();
    World from;
    const std::vector<Entity> living = fillWorld(from);
    WorldSaver saver{schema, *sc::io::builtInCodecs()[place]};
    const auto size = saver.saveNow(from, path);
    REQUIRE(size.has_value());
    CHECK(*size == std::filesystem::file_size(path));
    CHECK(saver.copiedBytes() == 0);
    World to;
    REQUIRE(loadWorld(to, schema, fileBytes(path)).has_value());
    checkSameWorld(from, to, living);
  }
  SECTION("with the rules, relations and custom components") {
    SaveSchema schema;
    schema.custom<Inventory>("test/inventory", 1, writeInventory, readInventory);
    schema.bytes<Position>("test/position", 1).skipIf([](Entity, const Position &position) {
      return position.x < 0.0f;
    });
    schema.skipEntitiesWith<Temporary>();
    sc::ecs::saveRelation<Weapon>(schema, "test/weapon", 1);
    World from;
    sc::ecs::relate<Weapon>(from, sc::ecs::Cascade::Destroy);
    const std::vector<Entity> entities = fillInventories(from, PAGE_SIZE + 10);
    from.emplace<Position>(entities[0], 1.0f, 1.0f);
    from.emplace<Position>(entities[1], -1.0f, 1.0f);
    from.emplace<Temporary>(entities[2]);
    from.emplace<Holder>(entities[3], entities[0]);
    from.emplace<Holder>(entities[4], entities[0]);
    from.emplace<Temporary>(entities[4]);

    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.saveNow(from, path).has_value());
    World to;
    REQUIRE(loadWorld(to, schema, fileBytes(path)).has_value());
    CHECK(to.contains<Position>(entities[0]));
    CHECK_FALSE(to.contains<Position>(entities[1]));
    CHECK_FALSE(to.valid(entities[2]));
    CHECK(sourcesOf(to, entities[0]) == std::vector<Entity>{entities[3]});
    CHECK(std::as_const(to).get<Inventory>(entities[6]).owner == ownerOf(6));
  }
  SECTION("what the snapshot before it took stays out of it") {
    const SaveSchema schema = basicSchema();
    World from;
    const std::vector<Entity> living = fillWorld(from);
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(from));
    from.get<Position>(living[0]).x = 77.0f;
    REQUIRE(saver.saveNow(from, path).has_value());
    World to;
    REQUIRE(loadWorld(to, schema, fileBytes(path)).has_value());
    CHECK(std::as_const(to).get<Position>(living[0]).x == 77.0f);

    // Its pages pointed into the columns: nothing may be left of that.
    std::vector<std::byte> image(sizeof(sc::ecs::internal::SaveHeader));
    CHECK_THROWS_AS(saver.writeTo(image), std::logic_error);
    REQUIRE(saver.snapshot(from, SaveCopy::Changed));
    CHECK(saver.copiedBytes() != 0);
    CHECK(saver.copyMatches(from));
    CHECK(written(saver) == fullImage(from, schema));
  }
  SECTION("a save on the way goes first") {
    const SaveSchema schema = basicSchema();
    World from;
    fillWorld(from);
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(from));
    auto task = saver.write(directory.path / "first.sav");
    REQUIRE(saver.saveNow(from, path).has_value());
    REQUIRE(task.get().has_value());
    CHECK(std::filesystem::exists(directory.path / "first.sav"));
  }
  SECTION("a test function that throws comes out, and no file") {
    SaveSchema schema;
    schema.bytes<Position>("test/position", 1).skipIf([](Entity, const Position &) -> bool {
      throw std::runtime_error("test");
    });
    World from;
    from.emplace<Position>(from.create(), 1.0f, 1.0f);
    WorldSaver saver{schema, sc::io::defaultCodec()};
    CHECK_THROWS_AS(static_cast<void>(saver.saveNow(from, path)), std::runtime_error);
    CHECK_FALSE(std::filesystem::exists(path));
  }
  SECTION("not the whole of a frame fits a codec that grows: stored as it is") {
    SaveSchema schema;
    schema.bytes<Position>("test/position", 1);
    World from;
    std::mt19937 generator(5); // NOLINT(bugprone-random-generator-seed)
    std::uniform_real_distribution<float> any(-1000.0f, 1000.0f);
    std::vector<Entity> entities;
    for (uint32_t i = 0; i < PAGE_SIZE; ++i) {
      entities.push_back(from.create());
      from.emplace<Position>(entities.back(), any(generator), any(generator));
    }
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.saveNow(from, path).has_value());
    World to;
    REQUIRE(loadWorld(to, schema, fileBytes(path)).has_value());
    CHECK(std::as_const(to).get<Position>(entities[9]).x == std::as_const(from).get<Position>(entities[9]).x);
  }
}

namespace {

  // What is not in the world.
  struct Scripts {
    std::string state;
    std::vector<Entity> watched;
  };

  SaveSchema blockSchema(Scripts &scripts, uint32_t version = 1) {
    SaveSchema schema;
    schema.bytes<Position>("test/position", 1);
    schema.skipEntitiesWith<Temporary>();
    schema.block(
        "test/scripts", version,
        [&scripts](sc::ecs::SaveWriter &writer) {
          writer.putString(scripts.state);
          writer.putEntities(scripts.watched);
        },
        [&scripts](sc::ecs::SaveReader &reader) {
          scripts.state = reader.getString();
          scripts.watched = reader.getEntities();
        });
    return schema;
  }

  // Where what a block holds lies in a save with this one block: its end.
  size_t endOfBlocks(std::span<const std::byte> image) {
    sc::ecs::internal::SaveHeader header{};
    std::memcpy(&header, image.data(), sizeof(header));
    return static_cast<size_t>(header.blocksOffset + header.blocksBytes);
  }

} // namespace

TEST_CASE("a block holds what is not in the world", "[ecs][save]") {
  sc::threading::init();
  Scripts scripts{.state = "level 3", .watched = {}};
  const SaveSchema schema = blockSchema(scripts);
  World from;
  const Entity kept = from.create();
  from.emplace<Position>(kept, 1.0f, 1.0f);
  const Entity gone = from.create();
  from.emplace<Temporary>(gone);
  scripts.watched = {gone, kept};

  SECTION("as it was at the snapshot, without what is left out") {
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(from));
    scripts.state = "later";
    std::vector<std::byte> image(saver.maxImageBytes());
    image.resize(saver.writeTo(image));
    World to;
    REQUIRE(loadWorld(to, schema, image).has_value());
    CHECK(scripts.state == "level 3");
    CHECK(scripts.watched == std::vector<Entity>{kept});
  }
  SECTION("with SaveCopy::Changed and saveNow as well") {
    const SaveDir directory;
    const std::filesystem::path path = directory.path / "world.sav";
    WorldSaver saver{schema, sc::io::defaultCodec()};
    REQUIRE(saver.snapshot(from, SaveCopy::Changed));
    scripts.state = "second";
    REQUIRE(saver.snapshot(from, SaveCopy::Changed));
    std::vector<std::byte> image(saver.maxImageBytes());
    image.resize(saver.writeTo(image));
    scripts.state = "third";
    REQUIRE(saver.saveNow(from, path).has_value());
    scripts.state = "none";
    World first;
    REQUIRE(loadWorld(first, schema, image).has_value());
    CHECK(scripts.state == "second");
    World second;
    REQUIRE(loadWorld(second, schema, fileBytes(path)).has_value());
    CHECK(scripts.state == "third");
  }
  SECTION("read sees the world, which is there by then") {
    SaveSchema schemaSeeing;
    schemaSeeing.bytes<Position>("test/position", 1);
    schemaSeeing.skipEntitiesWith<Temporary>();
    World to;
    bool seen = false;
    schemaSeeing.block(
        "test/seeing", 1, [](sc::ecs::SaveWriter &writer) { writer.put<uint8_t>(1); },
        [&](sc::ecs::SaveReader &reader) {
          static_cast<void>(reader.get<uint8_t>());
          seen = to.contains<Position>(kept);
        });
    REQUIRE(loadWorld(to, schemaSeeing, save(from, schemaSeeing)).has_value());
    CHECK(seen);
  }
  SECTION("many, large and empty, under a codec that packs") {
    SaveSchema many;
    many.bytes<Position>("test/position", 1);
    many.skipEntitiesWith<Temporary>();
    std::vector<std::byte> large(1 << 20, std::byte{7});
    std::vector<std::byte> read;
    int calls = 0;
    many.block(
        "test/large", 1, [&](sc::ecs::SaveWriter &writer) { writer.putBytes(large); },
        [&](sc::ecs::SaveReader &reader) {
          const auto bytes = reader.getBytes(reader.left());
          read.assign(bytes.begin(), bytes.end());
        });
    many.block(
        "test/empty", 1, [](sc::ecs::SaveWriter &) {}, [&](sc::ecs::SaveReader &) { ++calls; });
    const std::vector<std::byte> image = save(from, many);
    CHECK(image.size() < large.size() / 2);
    World to;
    REQUIRE(loadWorld(to, many, image).has_value());
    CHECK(read == large);
    CHECK(calls == 1);
  }
}

TEST_CASE("what a schema does not know of blocks", "[ecs][save]") {
  sc::threading::init();
  Scripts scripts{.state = "level 3", .watched = {}};
  const SaveSchema schema = blockSchema(scripts);
  World from;
  from.emplace<Position>(from.create(), 1.0f, 1.0f);
  const std::vector<std::byte> image = save(from, schema);
  World to;

  SECTION("a block it does not name is passed over") {
    SaveSchema other;
    other.bytes<Position>("test/position", 1);
    CHECK(loadWorld(to, other, image).has_value());
  }
  SECTION("also a damaged one") {
    SaveSchema other;
    other.bytes<Position>("test/position", 1);
    std::vector<std::byte> damaged = image;
    damaged[endOfBlocks(damaged) - 1] ^= std::byte{1};
    CHECK(loadWorld(to, other, damaged).has_value());
  }
  SECTION("but not damage on the way through them") {
    SaveSchema other;
    other.bytes<Position>("test/position", 1);
    std::vector<std::byte> damaged = image;
    sc::ecs::internal::SaveHeader header{};
    std::memcpy(&header, damaged.data(), sizeof(header));
    damaged[static_cast<size_t>(header.blocksOffset) + sizeof(sc::ecs::internal::BlockHead)] ^= std::byte{1};
    CHECK(loadWorld(to, other, damaged).error() == LoadError::Damaged);
  }
  SECTION("a damaged one it names is an error") {
    std::vector<std::byte> damaged = image;
    damaged[endOfBlocks(damaged) - 1] ^= std::byte{1};
    const auto loaded = loadWorld(to, schema, damaged);
    CHECK(loaded.error() == LoadError::Damaged);
    CHECK(loaded.error().name == "test/scripts");
  }
  SECTION("one it names and the save has not: read is not called") {
    SaveSchema more;
    more.bytes<Position>("test/position", 1);
    more.block(
        "test/more", 1, [](sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &) { FAIL("read of a block the save has not"); });
    CHECK(loadWorld(to, more, image).has_value());
  }
  SECTION("a newer version is refused, an older one read") {
    Scripts older;
    const SaveSchema oldest = blockSchema(older, 0);
    const auto loaded = loadWorld(to, oldest, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/scripts");
    Scripts later;
    const SaveSchema newest = blockSchema(later, 2);
    World other;
    REQUIRE(loadWorld(other, newest, image).has_value());
    CHECK(later.state == "level 3");
  }
}

TEST_CASE("a load reports blocks out of step with the schema", "[ecs][save]") {
  sc::threading::init();
  const auto write = [](sc::ecs::SaveWriter &writer) { writer.put<uint8_t>(1); };
  const auto read = [](sc::ecs::SaveReader &reader) { reader.skip(reader.left()); };
  SaveSchema saved;
  saved.block("game/scripts", 1, write, read);
  saved.block("mod/extra", 1, write);
  World from;
  const std::vector<std::byte> image = save(from, saved);
  World to;
  using Names = std::vector<std::string>;

  SECTION("nothing when they fit") {
    const auto loaded = loadWorld(to, saved, image);
    REQUIRE(loaded.has_value());
    CHECK(loaded->unusedBlocks.empty());
    CHECK(loaded->missingBlocks.empty());
  }
  SECTION("a name spelt wrong in both lists, and no error") {
    SaveSchema wrong;
    wrong.block("game/scrpits", 1, write, read);
    wrong.block("mod/extra", 1, write);
    const auto loaded = loadWorld(to, wrong, image);
    REQUIRE(loaded.has_value());
    CHECK(loaded->unusedBlocks == Names{"game/scripts"});
    CHECK(loaded->missingBlocks == Names{"game/scrpits"});
  }
  SECTION("not a block that is dropped on purpose") {
    SaveSchema dropping;
    dropping.block("game/scripts", 1, write, read);
    dropping.dropOnLoad("mod/extra");
    const auto loaded = loadWorld(to, dropping, image);
    REQUIRE(loaded.has_value());
    CHECK(loaded->unusedBlocks.empty());
  }
  SECTION("not a block the schema only writes and the save has not") {
    SaveSchema more;
    more.block("game/scripts", 1, write, read);
    more.block("mod/extra", 1, write);
    more.block("game/preview", 1, write);
    const auto loaded = loadWorld(to, more, image);
    REQUIRE(loaded.has_value());
    CHECK(loaded->missingBlocks.empty());
  }
}

TEST_CASE("a read function of a block has to take all of it", "[ecs][save]") {
  sc::threading::init();
  const auto loadedWith = [](auto read) {
    SaveSchema schema;
    schema.block(
        "test/block", 1, [](sc::ecs::SaveWriter &writer) { writer.put<uint32_t>(1); }, std::move(read));
    World from;
    World to;
    return loadWorld(to, schema, save(from, schema));
  };
  CHECK(loadedWith([](sc::ecs::SaveReader &reader) { static_cast<void>(reader.get<uint32_t>()); }).has_value());
  CHECK(loadedWith([](sc::ecs::SaveReader &reader) { reader.skip(reader.left()); }).has_value());
  const auto less = loadedWith([](sc::ecs::SaveReader &reader) { static_cast<void>(reader.get<uint16_t>()); });
  CHECK(less.error() == LoadError::Damaged);
  CHECK(less.error().name == "test/block");
  CHECK(less.error().unread == sizeof(uint16_t));
  CHECK(loadedWith([](sc::ecs::SaveReader &reader) { static_cast<void>(reader.get<uint64_t>()); }).error() ==
        LoadError::Damaged);
  CHECK(loadedWith([](sc::ecs::SaveReader &) { throw std::runtime_error("test"); }).error() == LoadError::Damaged);
}

TEST_CASE("readSaveBlock reads a block without the world", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.block("test/first", 1, [](sc::ecs::SaveWriter &writer) { writer.put<uint32_t>(1); });
  schema.block("test/preview", 4, [](sc::ecs::SaveWriter &writer) { writer.putString("a picture"); });
  World from;
  from.emplace<Position>(from.create(), 1.0f, 1.0f);
  std::vector<std::byte> image = save(from, schema);

  SECTION("behind another, with its version") {
    std::string text;
    uint32_t version = 0;
    const auto found = sc::ecs::readSaveBlock(image, "test/preview", [&](sc::ecs::SaveReader &reader) {
      version = reader.version();
      text = reader.getString();
    });
    REQUIRE(found.has_value());
    CHECK(*found);
    CHECK(text == "a picture");
    CHECK(version == 4);
  }
  SECTION("loadWorld has no use for one without read") {
    World to;
    CHECK(loadWorld(to, schema, image).has_value());
  }
  SECTION("none of the name") {
    const auto found = sc::ecs::readSaveBlock(image, "test/none", [](sc::ecs::SaveReader &) {
      FAIL("read of a block the save has not");
    });
    REQUIRE(found.has_value());
    CHECK_FALSE(*found);
  }
  SECTION("all of it or an error") {
    const auto found = sc::ecs::readSaveBlock(image, "test/preview", [](sc::ecs::SaveReader &) {});
    CHECK(found.error() == LoadError::Damaged);
    CHECK(found.error().name == "test/preview");
    CHECK(found.error().unread != 0);
  }
  SECTION("what the frames hold is not looked at") {
    sc::ecs::internal::SaveHeader header{};
    std::memcpy(&header, image.data(), sizeof(header));
    image[static_cast<size_t>(header.headerBytes)] ^= std::byte{1};
    std::string text;
    CHECK(sc::ecs::readSaveBlock(image, "test/preview", [&](sc::ecs::SaveReader &reader) {
            text = reader.getString();
          }).has_value());
    CHECK(text == "a picture");
    World to;
    CHECK(loadWorld(to, schema, image).error() == LoadError::Damaged);
  }
  SECTION("a damaged one") {
    image[endOfBlocks(image) - 1] ^= std::byte{1};
    const auto found = sc::ecs::readSaveBlock(image, "test/preview", [](sc::ecs::SaveReader &reader) {
      reader.skip(reader.left());
    });
    CHECK(found.error() == LoadError::Damaged);
    // The one in front of it is whole.
    uint32_t value = 0;
    CHECK(sc::ecs::readSaveBlock(image, "test/first", [&](sc::ecs::SaveReader &reader) {
            value = reader.get<uint32_t>();
          }).has_value());
    CHECK(value == 1);
  }
  SECTION("not a save") {
    const std::vector<std::byte> none(4096, std::byte{9});
    const auto found = sc::ecs::readSaveBlock(none, "test/preview", [](sc::ecs::SaveReader &) {});
    CHECK(found.error() == LoadError::NotASave);
  }
}

TEST_CASE("a schema refuses a block twice", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  const auto write = [](sc::ecs::SaveWriter &) {};
  schema.block("test/block", 1, write);
  CHECK_THROWS_AS(schema.block("test/block", 1, write), std::logic_error);
  CHECK_THROWS_AS(schema.block("test/position", 1, write), std::logic_error);
  CHECK_THROWS_AS(schema.block("", 1, write), std::logic_error);
  CHECK_THROWS_AS(schema.bytes<Health>("test/block", 1), std::logic_error);
}

namespace {

  struct LayoutBefore {
    float x;
    float y;
  };
  struct LayoutSwapped {
    float y;
    float x;
  };
  struct LayoutInt {
    float x;
    int32_t y;
  };
  struct LayoutPadded {
    uint8_t small;
    double large;
    float tail[3];
  };

} // namespace

TEST_CASE("a layout shows what the size cannot", "[ecs][save]") {
  sc::threading::init();
  SaveSchema before;
  before.bytes<LayoutBefore>("test/layout", 1).layout(&LayoutBefore::x, &LayoutBefore::y);
  World from;
  from.emplace<LayoutBefore>(from.create(), 1.0f, 2.0f);
  const std::vector<std::byte> image = save(from, before);
  World to;

  SECTION("the same loads") {
    CHECK(loadWorld(to, before, image).has_value());
  }
  SECTION("members that changed places") {
    SaveSchema now;
    now.bytes<LayoutSwapped>("test/layout", 1).layout(&LayoutSwapped::x, &LayoutSwapped::y);
    const auto loaded = loadWorld(to, now, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/layout");
  }
  SECTION("a member of another kind") {
    SaveSchema now;
    now.bytes<LayoutInt>("test/layout", 1).layout(&LayoutInt::x, &LayoutInt::y);
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("not checked without one on either side") {
    SaveSchema now;
    now.bytes<LayoutSwapped>("test/layout", 1);
    CHECK(loadWorld(to, now, image).has_value());
  }
  SECTION("a new version goes through migrate as ever") {
    SaveSchema now;
    now.bytes<LayoutSwapped>("test/layout", 2)
        .layout(&LayoutSwapped::x, &LayoutSwapped::y)
        .migrate<LayoutBefore>(1, [](const LayoutBefore &old) { return LayoutSwapped{.y = old.y, .x = old.x}; });
    REQUIRE(loadWorld(to, now, image).has_value());
    bool same = false;
    to.each<LayoutSwapped>([&](const LayoutSwapped &value) { same = value.x == 1.0f && value.y == 2.0f; });
    CHECK(same);
  }
}

TEST_CASE("a layout that leaves a member out is refused", "[ecs][save]") {
  SaveSchema schema;
  CHECK_NOTHROW(schema.bytes<LayoutPadded>("test/padded", 1)
                    .layout(&LayoutPadded::small, &LayoutPadded::large, &LayoutPadded::tail));
  SaveSchema gap;
  CHECK_THROWS_AS(gap.bytes<LayoutPadded>("test/padded", 1).layout(&LayoutPadded::small, &LayoutPadded::tail),
                  std::logic_error);
  SaveSchema end;
  CHECK_THROWS_AS(end.bytes<LayoutPadded>("test/padded", 1).layout(&LayoutPadded::small, &LayoutPadded::large),
                  std::logic_error);
  SaveSchema first;
  CHECK_THROWS_AS(first.bytes<LayoutBefore>("test/first", 1).layout(&LayoutBefore::y), std::logic_error);
  SaveSchema custom;
  auto rules = custom.custom<LayoutBefore>(
      "test/custom", 1, [](const LayoutBefore &, sc::ecs::SaveWriter &) {},
      [](sc::ecs::SaveReader &) { return LayoutBefore{}; });
  CHECK_THROWS_AS(rules.layout(&LayoutBefore::x, &LayoutBefore::y), std::logic_error);
}

// A save of format 1 that has to keep loading: its schema and what it holds are
// spelt out here on their own, and stay as they are. If this fails, the format
// has changed: that takes a new FORMAT_VERSION and a way to read this one, not a
// new file. To make the file, once, for a new format that keeps the old one:
//   SC_GOLDEN_OUT=tests/ecs/save_golden.inc build-debug/tests/test_ecs "[.golden-write]"
namespace {

  constexpr unsigned char GOLDEN_SAVE[] = {
#include "save_golden.inc"
  };

  struct GoldenPosition {
    float x;
    float y;
  };
  struct GoldenHealth {
    int32_t value;
  };
  struct GoldenTag {};
  struct GoldenLink {
    Entity entity;
  };
  struct GoldenName {
    std::string text;
  };
  struct GoldenGone {};
  struct GoldenClock {
    double seconds;
  };
  struct GoldenKind {};

  constexpr uint32_t GOLDEN_COUNT = 5000;

  // block holds what the block read, for checking.
  SaveSchema goldenSchema(std::string &block) {
    SaveSchema schema;
    schema.bytes<GoldenPosition>("golden/position", 1).layout(&GoldenPosition::x, &GoldenPosition::y);
    schema.bytes<GoldenHealth>("golden/health", 1);
    schema.bytes<GoldenTag>("golden/tag", 1);
    schema.bytes<GoldenLink>("golden/link", 1);
    schema.custom<GoldenName>(
        "golden/name", 1, [](const GoldenName &name, sc::ecs::SaveWriter &writer) { writer.putString(name.text); },
        [](sc::ecs::SaveReader &reader) { return GoldenName{reader.getString()}; });
    schema.skipEntitiesWith<GoldenGone>();
    schema.global<GoldenClock>("golden/clock", 1);
    schema.set<GoldenPosition, GoldenHealth>("golden/unit");
    sc::ecs::saveRelation<GoldenKind>(schema, "golden/kind", 1);
    schema.block(
        "golden/block", 1, [](sc::ecs::SaveWriter &writer) { writer.putString("what is not in the world"); },
        [&block](sc::ecs::SaveReader &reader) { block = reader.getString(); });
    return schema;
  }

  // Which indices are what, from the number alone.
  void fillGolden(World &world) {
    sc::ecs::relate<GoldenKind>(world, sc::ecs::Cascade::Orphan);
    std::vector<Entity> entities;
    for (uint32_t i = 0; i < GOLDEN_COUNT; ++i) {
      entities.push_back(i % 2 == 0 ? world.create<GoldenPosition, GoldenHealth>() : world.create());
    }
    world.setGlobal<GoldenClock>(12.5);
    for (uint32_t i = 0; i < GOLDEN_COUNT; ++i) {
      const Entity entity = entities[i];
      world.emplace<GoldenPosition>(entity, static_cast<float>(i), 2.0f);
      if (i % 2 == 0) {
        world.emplace<GoldenHealth>(entity, static_cast<int32_t>(i));
      }
      if (i % 64 == 0) {
        world.emplace<GoldenTag>(entity);
      }
      if (i % 5 == 0) {
        world.emplace<GoldenLink>(entity, entities[i / 2]);
      }
      if (i % 100 == 0) {
        world.emplace<GoldenName>(entity, "name " + std::to_string(i));
      }
      if (i % 11 == 0 && i != 0) {
        world.emplace<sc::ecs::Relation<GoldenKind>>(entity, entities[0]);
      }
    }
    for (uint32_t i = 0; i < GOLDEN_COUNT; ++i) {
      if (i % 7 == 6) {
        world.destroy(entities[i]);
      } else if (i % 13 == 12) {
        world.emplace<GoldenGone>(entities[i]);
      }
    }
  }

} // namespace

TEST_CASE("write the golden save", "[.golden-write]") {
  sc::threading::init();
  const char *const out = std::getenv("SC_GOLDEN_OUT"); // NOLINT(concurrency-mt-unsafe): nothing else runs yet
  REQUIRE(out != nullptr);
  std::string block;
  const SaveSchema schema = goldenSchema(block);
  World world;
  fillGolden(world);
  const std::vector<std::byte> image = save(world, schema);
  std::ofstream file{out};
  for (size_t i = 0; i < image.size(); ++i) {
    file << static_cast<unsigned>(image[i]) << (i % 24 == 23 ? ",\n" : ",");
  }
  file << '\n';
  REQUIRE(file.good());
}

TEST_CASE("a save of format 1 keeps loading", "[ecs][save]") {
  sc::threading::init();
  const auto image = std::as_bytes(std::span{GOLDEN_SAVE});
  sc::ecs::internal::SaveHeader header{};
  REQUIRE(image.size() >= sizeof(header));
  std::memcpy(&header, image.data(), sizeof(header));
  CHECK(header.format == 1);
  CHECK(header.format == sc::ecs::internal::FORMAT_VERSION);

  std::string block;
  const SaveSchema schema = goldenSchema(block);
  World world;
  sc::ecs::relate<GoldenKind>(world, sc::ecs::Cascade::Orphan);
  const auto loaded = loadWorld(world, schema, image);
  REQUIRE(loaded.has_value());
  CHECK(loaded->unusedBlocks.empty());
  CHECK(loaded->missingBlocks.empty());
  CHECK(block == "what is not in the world");
  CHECK(world.global<GoldenClock>().seconds == 12.5);

  // The same world made anew says what every entity has to hold.
  World made;
  fillGolden(made);
  size_t alive = 0;
  bool same = true;
  made.each<GoldenPosition>([&](Entity entity, const GoldenPosition &position) {
    if (made.contains<GoldenGone>(entity)) {
      same = same && !world.valid(entity);
      return;
    }
    ++alive;
    same = same && world.valid(entity) && world.contains<GoldenPosition>(entity);
    if (!same) {
      return;
    }
    same = same && std::as_const(world).get<GoldenPosition>(entity).x == position.x &&
           std::as_const(world).get<GoldenPosition>(entity).y == 2.0f;
    same = same && world.contains<GoldenHealth>(entity) == made.contains<GoldenHealth>(entity);
    if (made.contains<GoldenHealth>(entity)) {
      same = same && std::as_const(world).get<GoldenHealth>(entity).value ==
                         std::as_const(made).get<GoldenHealth>(entity).value;
    }
    same = same && world.contains<GoldenTag>(entity) == made.contains<GoldenTag>(entity);
    same = same && world.contains<GoldenLink>(entity) == made.contains<GoldenLink>(entity);
    same = same && world.contains<GoldenName>(entity) == made.contains<GoldenName>(entity);
    if (made.contains<GoldenName>(entity)) {
      same = same && std::as_const(world).get<GoldenName>(entity).text ==
                         std::as_const(made).get<GoldenName>(entity).text;
    }
    same = same && world.contains<sc::ecs::Relation<GoldenKind>>(entity) ==
                       made.contains<sc::ecs::Relation<GoldenKind>>(entity);
  });
  CHECK(same);
  CHECK(alive != 0);
  CHECK(world.alive() == alive);

  // What it goes on with: a set in its old area.
  const Entity next = world.create<GoldenPosition, GoldenHealth>();
  CHECK(world.valid(next));
}

TEST_CASE("an alias takes the old name of a save", "[ecs][save]") {
  sc::threading::init();
  const auto write = [](sc::ecs::SaveWriter &writer) { writer.put<uint8_t>(5); };
  SaveSchema old;
  old.bytes<Position>("old/position", 1);
  old.bytes<Health>("old/custom", 1);
  old.global<GameClock>("old/clock", 1);
  old.set<Position, Health>("old/unit");
  old.block("old/block", 1, write);
  World from;
  const Entity unit = from.create<Position, Health>();
  from.emplace<Position>(unit, 3.0f, 4.0f);
  from.emplace<Health>(unit, 9);
  from.setGlobal<GameClock>(7.0);
  const std::vector<std::byte> image = save(from, old);

  SaveSchema now;
  now.bytes<Position>("new/position", 1);
  now.bytes<Health>("new/custom", 1);
  now.global<GameClock>("new/clock", 1);
  now.set<Position, Health>("new/unit");
  int blockValue = 0;
  now.block("new/block", 1, write, [&](sc::ecs::SaveReader &reader) { blockValue = reader.get<uint8_t>(); });
  World to;

  SECTION("without one, the old name is unknown") {
    const auto loaded = loadWorld(to, now, image);
    CHECK(loaded.error() == LoadError::UnknownComponent);
    CHECK(loaded.error().name == "old/position");
  }
  SECTION("with one, all of it comes back") {
    now.alias("old/position", "new/position");
    now.alias("old/custom", "new/custom");
    now.alias("old/clock", "new/clock");
    now.alias("old/unit", "new/unit");
    now.alias("old/block", "new/block");
    const auto loaded = loadWorld(to, now, image);
    REQUIRE(loaded.has_value());
    CHECK(loaded->unusedBlocks.empty());
    CHECK(loaded->missingBlocks.empty());
    CHECK(std::as_const(to).get<Position>(unit).x == 3.0f);
    CHECK(std::as_const(to).get<Health>(unit).value == 9);
    CHECK(to.global<GameClock>().seconds == 7.0);
    CHECK(blockValue == 5);
    CHECK(sc::ecs::indexOf(to.create<Position, Health>()) >> sc::ecs::PAGE_BITS == sc::ecs::indexOf(unit) >> sc::ecs::PAGE_BITS);
    // Saved again, it holds the new names.
    World again;
    SaveSchema plain;
    plain.bytes<Position>("new/position", 1);
    plain.bytes<Health>("new/custom", 1);
    plain.global<GameClock>("new/clock", 1);
    plain.set<Position, Health>("new/unit");
    plain.block("new/block", 1, write);
    CHECK(loadWorld(again, plain, save(to, now)).has_value());
  }
  SECTION("what a name leads to may be dropped") {
    now.alias("old/position", "gone/position");
    now.alias("old/custom", "new/custom");
    now.alias("old/clock", "new/clock");
    now.dropOnLoad("gone/position");
    CHECK(loadWorld(to, now, image).has_value());
    CHECK_FALSE(to.contains<Position>(unit));
  }
}

TEST_CASE("a save with a name and its alias for one component is damaged", "[ecs][save]") {
  sc::threading::init();
  SaveSchema both;
  both.bytes<Position>("test/old", 1);
  both.bytes<OldPosition>("test/new", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<Position>(entity, 1.0f, 1.0f);
  from.emplace<OldPosition>(entity, 2.0f, 2.0f);
  SaveSchema now;
  now.bytes<Position>("test/new", 1);
  now.alias("test/old", "test/new");
  World to;
  const auto loaded = loadWorld(to, now, save(from, both));
  CHECK(loaded.error() == LoadError::Damaged);
}

TEST_CASE("a schema refuses an alias of a name in use", "[ecs][save]") {
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.dropOnLoad("test/dropped");
  schema.alias("test/old", "test/position");
  CHECK_NOTHROW(schema.alias("test/older", "test/position"));
  CHECK_THROWS_AS(schema.alias("test/position", "test/other"), std::logic_error);
  CHECK_THROWS_AS(schema.alias("test/dropped", "test/position"), std::logic_error);
  CHECK_THROWS_AS(schema.alias("test/old", "test/position"), std::logic_error);
  CHECK_THROWS_AS(schema.alias("test/a", "test/a"), std::logic_error);
  CHECK_THROWS_AS(schema.alias("", "test/position"), std::logic_error);
  CHECK_THROWS_AS(schema.alias("test/b", "test/old"), std::logic_error);
  CHECK_THROWS_AS(schema.alias("test/position2", ""), std::logic_error);
  CHECK_THROWS_AS(schema.bytes<Health>("test/old", 1), std::logic_error);
  CHECK_THROWS_AS(schema.dropOnLoad("test/old"), std::logic_error);
}

TEST_CASE("readSaveBlock of a path reads what it needs of the file", "[ecs][save]") {
  sc::threading::init();
  const SaveDir directory;
  const std::filesystem::path path = directory.path / "world.sav";
  SaveSchema schema;
  schema.bytes<Position>("test/position", 1);
  schema.block("test/first", 1, [](sc::ecs::SaveWriter &writer) { writer.put<uint32_t>(1); });
  schema.block("test/preview", 4, [](sc::ecs::SaveWriter &writer) { writer.putString("a picture"); });
  World from;
  for (uint32_t i = 0; i < 3 * PAGE_SIZE; ++i) {
    from.emplace<Position>(from.create(), static_cast<float>(i), 1.0f);
  }
  WorldSaver saver{schema, sc::io::noneCodec()};
  REQUIRE(saver.snapshot(from));
  REQUIRE(saver.writeFile(path).has_value());
  std::vector<std::byte> image = fileBytes(path);
  sc::ecs::internal::SaveHeader header{};
  std::memcpy(&header, image.data(), sizeof(header));
  const auto rewrite = [&] {
    std::ofstream file{path, std::ios::binary};
    file.write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
  };
  std::string text;
  uint32_t version = 0;
  const auto preview = [&](sc::ecs::SaveReader &reader) {
    version = reader.version();
    text = reader.getString();
  };

  SECTION("behind another, with its version") {
    const auto found = sc::ecs::readSaveBlock(path, "test/preview", preview);
    REQUIRE(found.has_value());
    CHECK(*found);
    CHECK(text == "a picture");
    CHECK(version == 4);
  }
  SECTION("none of the name") {
    const auto found = sc::ecs::readSaveBlock(path, "test/none", preview);
    REQUIRE(found.has_value());
    CHECK_FALSE(*found);
  }
  SECTION("all of it or an error") {
    const auto found = sc::ecs::readSaveBlock(path, "test/preview", [](sc::ecs::SaveReader &) {});
    CHECK(found.error() == LoadError::Damaged);
    CHECK(found.error().name == "test/preview");
    CHECK(found.error().unread != 0);
  }
  SECTION("what lies in front of and behind the blocks is not looked at") {
    image[static_cast<size_t>(header.headerBytes)] ^= std::byte{1};
    image.back() ^= std::byte{1};
    rewrite();
    CHECK(sc::ecs::readSaveBlock(path, "test/preview", preview).has_value());
    CHECK(text == "a picture");
  }
  SECTION("a damaged header") {
    image[offsetof(sc::ecs::internal::SaveHeader, metaRaw)] ^= std::byte{1};
    rewrite();
    CHECK(sc::ecs::readSaveBlock(path, "test/preview", preview).error() == LoadError::Damaged);
  }
  SECTION("a damaged head on the way") {
    image[static_cast<size_t>(header.blocksOffset) + sizeof(sc::ecs::internal::BlockHead)] ^= std::byte{1};
    rewrite();
    CHECK(sc::ecs::readSaveBlock(path, "test/preview", preview).error() == LoadError::Damaged);
  }
  SECTION("a damaged block") {
    image[static_cast<size_t>(header.metaOffset) - 1] ^= std::byte{1};
    rewrite();
    CHECK(sc::ecs::readSaveBlock(path, "test/preview", preview).error() == LoadError::Damaged);
  }
  SECTION("a file cut off") {
    image.resize(image.size() - 1);
    rewrite();
    CHECK(sc::ecs::readSaveBlock(path, "test/preview", preview).error() == LoadError::Damaged);
  }
  SECTION("too short to be a save") {
    image.resize(8);
    rewrite();
    CHECK(sc::ecs::readSaveBlock(path, "test/preview", preview).error() == LoadError::NotASave);
  }
  SECTION("not a save") {
    std::ranges::fill(image, std::byte{9});
    rewrite();
    CHECK(sc::ecs::readSaveBlock(path, "test/preview", preview).error() == LoadError::NotASave);
  }
  SECTION("no such file") {
    CHECK(sc::ecs::readSaveBlock(directory.path / "none.sav", "test/preview", preview).error() ==
          LoadError::CannotRead);
  }
}

TEST_CASE("readSaveBlock of a path passes over a longer header", "[ecs][save]") {
  sc::threading::init();
  const SaveDir directory;
  const std::filesystem::path path = directory.path / "world.sav";
  ForgedSave forged;
  forged.headerExtra.assign(40, std::byte{0x5a});
  const std::vector<std::byte> image = forged.image();
  {
    std::ofstream file{path, std::ios::binary};
    file.write(reinterpret_cast<const char *>(image.data()), static_cast<std::streamsize>(image.size()));
  }
  const auto found = sc::ecs::readSaveBlock(path, "test/none", [](sc::ecs::SaveReader &) {});
  REQUIRE(found.has_value());
  CHECK_FALSE(*found);
}

TEST_CASE("warm fetches the memory of the next snapshot", "[ecs][save]") {
  sc::threading::init();
  const SaveSchema schema = basicSchema();
  World world;
  trackAll(world);
  const std::vector<Entity> living = fillWorld(world);
  WorldSaver saver{schema, sc::io::defaultCodec()};

  SECTION("which takes it and writes the same save") {
    saver.warm(world).get();
    CHECK_FALSE(saver.writing());
    const size_t warmed = saver.warmPages();
    CHECK(warmed != 0);
    REQUIRE(saver.snapshot(world));
    CHECK(saver.warmPages() == 0);
    CHECK(saver.copyMatches(world));
    CHECK(written(saver) == fullImage(world, schema));
  }
  SECTION("only for pages the copy has no buffer for") {
    REQUIRE(saver.snapshot(world));
    saver.warm(world).get();
    CHECK(saver.warmPages() == 0);
    // More pages, of which only the new ones need one.
    for (uint32_t i = 0; i < 3 * PAGE_SIZE; ++i) {
      world.emplace<Position>(world.create(), 1.0f, 1.0f);
    }
    saver.warm(world).get();
    const size_t warmed = saver.warmPages();
    CHECK(warmed != 0);
    saver.warm(world).get();
    CHECK(saver.warmPages() == warmed);
    REQUIRE(saver.snapshot(world, SaveCopy::Changed));
    CHECK(saver.warmPages() == 0);
    CHECK(written(saver) == fullImage(world, schema));
  }
  SECTION("counts as a write on its way from the call on") {
    auto job = saver.warmJob(world);
    CHECK(saver.writing());
    CHECK_FALSE(saver.snapshot(world));
    CHECK_THROWS_AS(static_cast<void>(saver.warmJob(world)), std::logic_error);
    job();
    CHECK_FALSE(saver.writing());
    CHECK(saver.snapshot(world));
  }
  SECTION("gone without having run") {
    { auto job = saver.warmJob(world); }
    CHECK_FALSE(saver.writing());
    CHECK(saver.warmPages() == 0);
    CHECK(saver.snapshot(world));
  }
  SECTION("the game goes on meanwhile, and pages made since fetch their own") {
    auto task = saver.warm(world);
    for (uint32_t i = 0; i < 2 * PAGE_SIZE; ++i) {
      world.emplace<Position>(world.create(), 2.0f, 2.0f);
    }
    world.get<Position>(living[0]).x = 77.0f;
    task.get();
    REQUIRE(saver.snapshot(world));
    CHECK(saver.copyMatches(world));
    CHECK(written(saver) == fullImage(world, schema));
  }
  SECTION("release gives it back, after waiting for it") {
    auto task = saver.warm(world);
    saver.release();
    CHECK(saver.warmPages() == 0);
    task.get();
    REQUIRE(saver.snapshot(world));
    CHECK(written(saver) == fullImage(world, schema));
  }
  SECTION("pages left over stay for the next ones") {
    saver.warm(world).get();
    const size_t warmed = saver.warmPages();
    REQUIRE(saver.snapshot(world));
    world.destroy(std::span<const Entity>{living});
    REQUIRE(saver.snapshot(world));
    CHECK(saver.warmPages() <= warmed);
    CHECK(written(saver) == fullImage(world, schema));
  }
}

namespace {

  struct ReflectBefore {
    float x;
    float y;
  };
  struct ReflectSwapped {
    float y;
    float x;
  };
  struct ReflectRenamed {
    float x;
    float height;
  };
  struct ReflectMixed {
    float a;
    int32_t b;
  };
  struct ReflectMixedSwapped {
    int32_t b;
    float a;
  };
  struct ReflectInt {
    float x;
    int32_t y;
  };
  struct ReflectInner {
    float a;
    int32_t b;
  };
  struct ReflectInnerSwapped {
    int32_t b;
    float a;
  };
  struct ReflectOuter {
    uint8_t small;
    ReflectInner inner;
    float array[3];
    ReflectInner inners[2];
  };
  struct ReflectOuterChanged {
    uint8_t small;
    ReflectInnerSwapped inner;
    float array[3];
    ReflectInner inners[2];
  };
  struct ReflectArrayChanged {
    uint8_t small;
    ReflectInner inner;
    float array[3];
    ReflectInnerSwapped inners[2];
  };
  struct ReflectEmpty {};
  struct ReflectHandle {
    Entity entity;
    float weight;
  };

  // 40 members, for what has no limit on them.
  struct ReflectMany {
    float a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, b0, b1, b2, b3, b4, b5, b6, b7, b8, b9;
    float c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, d0, d1, d2, d3, d4, d5, d6, d7, d8, d9;
  };

} // namespace

TEST_CASE("reflect works out a layout from the type", "[ecs][save]") {
  sc::threading::init();
  const auto loadedAs = [](auto type, const std::vector<std::byte> &image) {
    SaveSchema now;
    now.reflect<typename decltype(type)::type>("test/reflect", 1);
    World to;
    return loadWorld(to, now, image);
  };
  SaveSchema before;
  before.reflect<ReflectBefore>("test/reflect", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<ReflectBefore>(entity, 1.0f, 2.0f);
  const std::vector<std::byte> image = save(from, before);

  SECTION("the same loads, with its values") {
    World to;
    REQUIRE(loadWorld(to, before, image).has_value());
    CHECK(std::as_const(to).get<ReflectBefore>(entity).y == 2.0f);
  }
  SECTION("a member of another kind") {
    const auto loaded = loadedAs(std::type_identity<ReflectInt>{}, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/reflect");
  }
  SECTION("members of one kind that changed places") {
    CHECK(loadedAs(std::type_identity<ReflectSwapped>{}, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("a member that is only renamed") {
    CHECK(loadedAs(std::type_identity<ReflectRenamed>{}, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("members of different kinds that changed places") {
    SaveSchema mixed;
    mixed.reflect<ReflectMixed>("test/mixed", 1);
    World source;
    source.emplace<ReflectMixed>(source.create(), 1.0f, 2);
    SaveSchema now;
    now.reflect<ReflectMixedSwapped>("test/mixed", 1);
    World to;
    CHECK(loadWorld(to, now, save(source, mixed)).error() == LoadError::ComponentMismatch);
  }
  SECTION("a new version goes through migrate") {
    SaveSchema now;
    now.reflect<ReflectSwapped>("test/reflect", 2).migrate<ReflectBefore>(1, [](const ReflectBefore &old) {
      return ReflectSwapped{.y = old.y, .x = old.x};
    });
    World to;
    REQUIRE(loadWorld(to, now, image).has_value());
    CHECK(std::as_const(to).get<ReflectSwapped>(entity).x == 1.0f);
  }
  SECTION("not what a layout makes of the same members, which knows no names") {
    SaveSchema now;
    now.bytes<ReflectBefore>("test/reflect", 1).layout(&ReflectBefore::x, &ReflectBefore::y);
    World to;
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
}

TEST_CASE("reflect looks into structs and arrays", "[ecs][save]") {
  sc::threading::init();
  SaveSchema before;
  before.reflect<ReflectOuter>("test/reflect", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<ReflectOuter>(entity, ReflectOuter{.small = 1, .inner = {.a = 2.0f, .b = 3}, .array = {4.0f, 5.0f, 6.0f}, .inners = {}});
  const std::vector<std::byte> image = save(from, before);

  SECTION("the same") {
    World to;
    REQUIRE(loadWorld(to, before, image).has_value());
    CHECK(std::as_const(to).get<ReflectOuter>(entity).array[2] == 6.0f);
  }
  SECTION("members changed inside a struct") {
    SaveSchema now;
    now.reflect<ReflectOuterChanged>("test/reflect", 1);
    World to;
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("members changed inside an array of structs") {
    SaveSchema now;
    now.reflect<ReflectArrayChanged>("test/reflect", 1);
    World to;
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
}

TEST_CASE("reflect takes tags, handles and many members", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.reflect<ReflectEmpty>("test/empty", 1);
  schema.reflect<ReflectHandle>("test/handle", 1);
  schema.reflect<ReflectMany>("test/many", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<ReflectEmpty>(entity);
  from.emplace<ReflectHandle>(entity, entity, 1.5f);
  ReflectMany many{};
  many.d9 = 9.0f;
  from.emplace<ReflectMany>(entity, many);
  World to;
  REQUIRE(loadWorld(to, schema, save(from, schema)).has_value());
  CHECK(to.contains<ReflectEmpty>(entity));
  CHECK(std::as_const(to).get<ReflectHandle>(entity).entity == entity);
  CHECK(std::as_const(to).get<ReflectMany>(entity).d9 == 9.0f);
}

TEST_CASE("a schema refuses reflect as it does bytes", "[ecs][save]") {
  SaveSchema schema;
  schema.reflect<ReflectBefore>("test/reflect", 1);
  CHECK_THROWS_AS(schema.reflect<ReflectBefore>("test/other", 1), std::logic_error);
  CHECK_THROWS_AS(schema.reflect<ReflectSwapped>("test/reflect", 1), std::logic_error);
}

namespace {

  struct ByNameInnerOld {
    float a;
    float b;
  };
  struct ByNameInnerNow {
    float b;
    float a;
    float c = 7.0f;
  };
  struct ByNameOld {
    float x;
    float y;
    int32_t gone;
    ByNameInnerOld inner;
    float list[2];
  };
  struct ByNameNow {
    float y;
    float x;
    int32_t added = 5;
    ByNameInnerNow inner;
    float list[2];
  };
  struct WrongOld {
    float x;
    int32_t y;
    int32_t gone;
    ByNameInnerOld inner;
    float list[2];
  };

} // namespace

TEST_CASE("migrateByName copies what has the same name", "[ecs][save]") {
  sc::threading::init();
  SaveSchema old;
  old.reflect<ByNameOld>("test/name", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<ByNameOld>(entity, ByNameOld{.x = 1.0f,
                                            .y = 2.0f,
                                            .gone = 3,
                                            .inner = {.a = 4.0f, .b = 5.0f},
                                            .list = {6.0f, 7.0f}});
  const std::vector<std::byte> image = save(from, old);
  SaveSchema now;
  now.reflect<ByNameNow>("test/name", 2).migrateByName<ByNameOld>(1, sc::ecs::drop<"gone">);
  World to;
  REQUIRE(loadWorld(to, now, image).has_value());
  const ByNameNow &value = std::as_const(to).get<ByNameNow>(entity);
  CHECK(value.x == 1.0f);
  CHECK(value.y == 2.0f);
  CHECK(value.added == 5);
  CHECK(value.inner.a == 4.0f);
  CHECK(value.inner.b == 5.0f);
  CHECK(value.inner.c == 7.0f);
  CHECK(value.list[1] == 7.0f);
}

TEST_CASE("an old type must be what the save says", "[ecs][save]") {
  sc::threading::init();
  SaveSchema old;
  old.reflect<ByNameOld>("test/name", 1);
  World from;
  from.emplace<ByNameOld>(from.create(), ByNameOld{});
  const std::vector<std::byte> image = save(from, old);
  World to;

  SECTION("another one of the same size is refused") {
    SaveSchema now;
    now.reflect<ByNameNow>("test/name", 2).migrate<WrongOld>(1, [](const WrongOld &) { return ByNameNow{}; });
    const auto loaded = loadWorld(to, now, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/name");
  }
  SECTION("the right one loads") {
    SaveSchema now;
    now.reflect<ByNameNow>("test/name", 2).migrate<ByNameOld>(1, [](const ByNameOld &) { return ByNameNow{}; });
    CHECK(loadWorld(to, now, image).has_value());
  }
  SECTION("a save of a layout by hand is told as well") {
    SaveSchema manual;
    manual.bytes<ReflectBefore>("test/manual", 1).layout(&ReflectBefore::x, &ReflectBefore::y);
    World source;
    source.emplace<ReflectBefore>(source.create(), 1.0f, 2.0f);
    const std::vector<std::byte> saved = save(source, manual);
    SaveSchema right;
    right.reflect<ReflectRenamed>("test/manual", 2).migrate<ReflectBefore>(1, [](const ReflectBefore &) {
      return ReflectRenamed{};
    });
    World good;
    CHECK(loadWorld(good, right, saved).has_value());
    SaveSchema wrong;
    wrong.reflect<ReflectRenamed>("test/manual", 2).migrate<ReflectInt>(1, [](const ReflectInt &) {
      return ReflectRenamed{};
    });
    World bad;
    CHECK(loadWorld(bad, wrong, saved).error() == LoadError::ComponentMismatch);
  }
}

// On every compiler the same: this is in the saves made with reflect. If it fails, the
// spelling of names by a compiler changed, or the hash: see memberNameIn.
constexpr uint64_t REFLECT_HASH_BEFORE = 17723524412279089570u;
constexpr uint64_t REFLECT_HASH_OUTER = 10540477279271593819u;

constexpr uint64_t REFLECT_HASH_ARRAY = 5521996277874356719u;

namespace {

  struct ReflectStdArray {
    uint32_t count;
    std::array<float, 3> values;
    std::array<ReflectInner, 2> inners;
  };
  struct ReflectStdArrayChanged {
    uint32_t count;
    std::array<float, 3> values;
    std::array<ReflectInnerSwapped, 2> inners;
  };

} // namespace

TEST_CASE("std::array counts as an array to reflect", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.reflect<ReflectStdArray>("test/array", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<ReflectStdArray>(entity, ReflectStdArray{.count = 3, .values = {1.0f, 2.0f, 3.0f}, .inners = {}});
  const std::vector<std::byte> image = save(from, schema);

  SECTION("whatever the standard library calls its member") {
    // The same on Linux and on Windows, where this runs as well.
    CHECK(sc::ecs::internal::reflectHash<ReflectStdArray>() == REFLECT_HASH_ARRAY);
    World to;
    REQUIRE(loadWorld(to, schema, image).has_value());
    CHECK(std::as_const(to).get<ReflectStdArray>(entity).values[2] == 3.0f);
  }
  SECTION("what is inside it is looked into") {
    SaveSchema now;
    now.reflect<ReflectStdArrayChanged>("test/array", 1);
    World to;
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
}

TEST_CASE("acceptHash takes a layout that is known to be right", "[ecs][save]") {
  sc::threading::init();
  SaveSchema before;
  before.reflect<ReflectBefore>("test/reflect", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<ReflectBefore>(entity, 1.0f, 2.0f);
  const std::vector<std::byte> image = save(from, before);

  SaveSchema refused;
  refused.reflect<ReflectRenamed>("test/reflect", 1);
  World first;
  const auto loaded = loadWorld(first, refused, image);
  REQUIRE(loaded.error() == LoadError::ComponentMismatch);
  CHECK(loaded.error().savedHash == sc::ecs::internal::reflectHash<ReflectBefore>());
  CHECK(loaded.error().expectedHash == sc::ecs::internal::reflectHash<ReflectRenamed>());

  SECTION("what the failure says loads, with the values of the bytes") {
    SaveSchema now;
    now.reflect<ReflectRenamed>("test/reflect", 1).acceptHash(loaded.error().savedHash);
    World to;
    REQUIRE(loadWorld(to, now, image).has_value());
    CHECK(std::as_const(to).get<ReflectRenamed>(entity).height == 2.0f);
  }
  SECTION("another one does not") {
    SaveSchema now;
    now.reflect<ReflectRenamed>("test/reflect", 1).acceptHash(loaded.error().savedHash + 1);
    World to;
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("also for an old type") {
    SaveSchema now;
    now.reflect<ReflectRenamed>("test/reflect", 2)
        .migrate<ReflectInt>(1, [](const ReflectInt &old) { return ReflectRenamed{.x = old.x, .height = 9.0f}; })
        .acceptHash(loaded.error().savedHash);
    World to;
    REQUIRE(loadWorld(to, now, image).has_value());
    CHECK(std::as_const(to).get<ReflectRenamed>(entity).height == 9.0f);
    SaveSchema strict;
    strict.reflect<ReflectRenamed>("test/reflect", 2).migrate<ReflectInt>(1, [](const ReflectInt &) {
      return ReflectRenamed{};
    });
    World other;
    const auto wrong = loadWorld(other, strict, image);
    CHECK(wrong.error() == LoadError::ComponentMismatch);
    CHECK(wrong.error().savedHash == loaded.error().savedHash);
    CHECK(wrong.error().expectedHash == sc::ecs::internal::reflectHash<ReflectInt>());
  }
  SECTION("not for a custom component") {
    SaveSchema custom;
    auto rules = custom.custom<ReflectBefore>(
        "test/custom", 1, [](const ReflectBefore &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &) { return ReflectBefore{}; });
    CHECK_THROWS_AS(rules.acceptHash(1), std::logic_error);
  }
}

TEST_CASE("the hash of reflect stays", "[ecs][save]") {
  CHECK(sc::ecs::internal::memberNames<ReflectBefore>()[1] == "y");
  CHECK(sc::ecs::internal::memberNames<ReflectOuter>()[3] == "inners");
  CHECK(sc::ecs::internal::reflectHash<ReflectBefore>() == REFLECT_HASH_BEFORE);
  CHECK(sc::ecs::internal::reflectHash<ReflectOuter>() == REFLECT_HASH_OUTER);
}

static_assert(std::is_constructible_v<WorldSaver, const SaveSchema &, const sc::io::Codec &>);
static_assert(!std::is_constructible_v<WorldSaver, SaveSchema, const sc::io::Codec &>);
static_assert(!std::is_constructible_v<WorldSaver, const SaveSchema &, sc::io::Codec &&>);

TEST_CASE("nothing is written that could not be loaded", "[ecs][save]") {
  using sc::ecs::internal::checkSavedBytes;
  using sc::ecs::internal::MAX_CUSTOM_FRAME_BYTES;
  CHECK_NOTHROW(checkSavedBytes(MAX_CUSTOM_FRAME_BYTES, MAX_CUSTOM_FRAME_BYTES, "test"));
  CHECK_THROWS_AS(checkSavedBytes(MAX_CUSTOM_FRAME_BYTES + 1, MAX_CUSTOM_FRAME_BYTES, "test"), std::length_error);
}

namespace {

  struct GlobalMixed {
    float a;
    int32_t b;
  };
  struct GlobalSwapped {
    int32_t b;
    float a;
  };
  struct GlobalFloats {
    float x;
    float y;
  };
  struct GlobalFloatsSwapped {
    float y;
    float x;
  };

} // namespace

TEST_CASE("a global value is checked as reflect does", "[ecs][save]") {
  sc::threading::init();
  SaveSchema before;
  before.global<GlobalFloats>("test/global", 1);
  World from;
  from.setGlobal<GlobalFloats>(1.0f, 2.0f);
  const std::vector<std::byte> image = save(from, before);
  World to;

  SECTION("the same loads") {
    REQUIRE(loadWorld(to, before, image).has_value());
    CHECK(to.global<GlobalFloats>().y == 2.0f);
  }
  SECTION("members of one kind that changed places") {
    SaveSchema now;
    now.global<GlobalFloatsSwapped>("test/global", 1);
    const auto loaded = loadWorld(to, now, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().name == "test/global");
    CHECK(loaded.error().savedHash == sc::ecs::internal::reflectHash<GlobalFloats>());
    CHECK(loaded.error().expectedHash == sc::ecs::internal::reflectHash<GlobalFloatsSwapped>());
  }
  SECTION("members of different kinds") {
    SaveSchema mixed;
    mixed.global<GlobalMixed>("test/mixed", 1);
    World source;
    source.setGlobal<GlobalMixed>(1.0f, 2);
    SaveSchema now;
    now.global<GlobalSwapped>("test/mixed", 1);
    CHECK(loadWorld(to, now, save(source, mixed)).error() == LoadError::ComponentMismatch);
  }
  SECTION("what is accepted loads") {
    SaveSchema now;
    now.global<GlobalFloatsSwapped>("test/global", 1);
    now.acceptGlobalHash("test/global", sc::ecs::internal::reflectHash<GlobalFloats>());
    REQUIRE(loadWorld(to, now, image).has_value());
    CHECK(to.global<GlobalFloatsSwapped>().y == 1.0f);
  }
  SECTION("acceptGlobalHash wants one that is there, as bytes") {
    SaveSchema now;
    CHECK_THROWS_AS(now.acceptGlobalHash("test/none", 1), std::logic_error);
    now.global<std::string>(
        "test/text", 1, [](const std::string &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &) { return std::string{}; });
    CHECK_THROWS_AS(now.acceptGlobalHash("test/text", 1), std::logic_error);
  }
  SECTION("under an alias as well") {
    SaveSchema now;
    now.global<GlobalFloatsSwapped>("test/new", 1);
    now.alias("test/global", "test/new");
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
  }
  SECTION("functions read what they read") {
    SaveSchema now;
    now.global<GlobalFloatsSwapped>(
        "test/global", 1, [](const GlobalFloatsSwapped &, sc::ecs::SaveWriter &) {},
        [](sc::ecs::SaveReader &reader) {
          const auto old = reader.get<GlobalFloats>();
          return GlobalFloatsSwapped{.y = old.y, .x = old.x};
        });
    REQUIRE(loadWorld(to, now, image).has_value());
    CHECK(to.global<GlobalFloatsSwapped>().y == 2.0f);
  }
}

// A save written on Linux, which has to be what Windows writes to the byte, and loads
// on both: all this runs on both. Without padding in its types, and without a codec,
// whose output may differ by version. To make the file, once, as for the other one:
//   SC_GOLDEN_OUT=tests/ecs/save_golden_reflect.inc build-debug/tests/test_ecs "[.golden-reflect-write]"
namespace {

  constexpr unsigned char GOLDEN_REFLECT_SAVE[] = {
#include "save_golden_reflect.inc"
  };

  struct PlatformInner {
    float a;
    int32_t b;
  };
  struct PlatformUnit {
    int32_t count;
    float speed;
    std::array<float, 2> values;
    PlatformInner inner;
    std::array<PlatformInner, 2> inners;
    float list[2];
  };
  struct PlatformLink {
    Entity entity;
  };
  struct PlatformClock {
    double seconds;
  };

  SaveSchema platformSchema() {
    SaveSchema schema;
    schema.reflect<PlatformUnit>("platform/unit", 1);
    schema.reflect<PlatformLink>("platform/link", 1);
    schema.custom<std::string>(
        "platform/text", 1, [](const std::string &text, sc::ecs::SaveWriter &writer) { writer.putString(text); },
        [](sc::ecs::SaveReader &reader) { return reader.getString(); });
    schema.global<PlatformClock>("platform/clock", 1);
    schema.set<PlatformUnit, PlatformLink>("platform/set");
    schema.block("platform/block", 1, [](sc::ecs::SaveWriter &writer) { writer.putString("block"); });
    return schema;
  }

  std::vector<Entity> fillPlatform(World &world) {
    std::vector<Entity> entities;
    for (uint32_t i = 0; i < 300; ++i) {
      const Entity entity = world.create<PlatformUnit, PlatformLink>();
      const auto value = static_cast<float>(i);
      world.emplace<PlatformUnit>(
          entity, PlatformUnit{.count = static_cast<int32_t>(i),
                               .speed = value,
                               .values = {value, 1.0f},
                               .inner = {.a = value, .b = 2},
                               .inners = {PlatformInner{.a = 3.0f, .b = 4}, PlatformInner{.a = 5.0f, .b = 6}},
                               .list = {7.0f, value}});
      if (i % 3 == 0) {
        world.emplace<PlatformLink>(entity, entities.empty() ? entity : entities.back());
      }
      if (i % 50 == 0) {
        world.emplace<std::string>(entity, "text " + std::to_string(i));
      }
      entities.push_back(entity);
    }
    world.destroy(entities[17]);
    world.setGlobal<PlatformClock>(2.5);
    return entities;
  }

} // namespace

TEST_CASE("write the save for other platforms", "[.golden-reflect-write]") {
  sc::threading::init();
  const char *const out = std::getenv("SC_GOLDEN_OUT"); // NOLINT(concurrency-mt-unsafe): nothing else runs yet
  REQUIRE(out != nullptr);
  const SaveSchema schema = platformSchema();
  World world;
  fillPlatform(world);
  const std::vector<std::byte> image = save(world, schema, sc::io::noneCodec());
  std::ofstream file{out};
  for (size_t i = 0; i < image.size(); ++i) {
    file << static_cast<unsigned>(image[i]) << (i % 24 == 23 ? ",\n" : ",");
  }
  file << '\n';
  REQUIRE(file.good());
}

TEST_CASE("a save is the same on every platform", "[ecs][save]") {
  sc::threading::init();
  const auto golden = std::as_bytes(std::span{GOLDEN_REFLECT_SAVE});
  const SaveSchema schema = platformSchema();
  World world;
  const std::vector<Entity> entities = fillPlatform(world);

  SECTION("written to the byte") {
    const std::vector<std::byte> image = save(world, schema, sc::io::noneCodec());
    CHECK(image.size() == golden.size());
    CHECK(std::ranges::equal(image, golden));
  }
  SECTION("and loads with its values") {
    World to;
    const auto loaded = loadWorld(to, schema, golden);
    REQUIRE(loaded.has_value());
    CHECK(loaded->unusedBlocks.empty());
    CHECK(to.global<PlatformClock>().seconds == 2.5);
    CHECK_FALSE(to.valid(entities[17]));
    const PlatformUnit &unit = std::as_const(to).get<PlatformUnit>(entities[299]);
    CHECK(unit.count == 299);
    CHECK(unit.values[1] == 1.0f);
    CHECK(unit.inners[1].b == 6);
    CHECK(unit.list[1] == 299.0f);
    CHECK(std::as_const(to).get<std::string>(entities[50]) == "text 50");
    CHECK(std::as_const(to).get<PlatformLink>(entities[3]).entity == entities[2]);
    std::string block;
    const auto found = sc::ecs::readSaveBlock(golden, "platform/block",
                                              [&](sc::ecs::SaveReader &reader) { block = reader.getString(); });
    REQUIRE(found.has_value());
    CHECK(block == "block");
  }
}

TEST_CASE("bytes changed behind the checksums neither crash a load nor its world", "[ecs][save]") {
  sc::threading::init();
  const std::vector<std::byte> seed = sc::ecs::test::fuzzSeed();
  REQUIRE_FALSE(seed.empty());

  SECTION("repairing what is whole changes nothing") {
    std::vector<std::byte> same = seed;
    sc::ecs::test::repairChecksums(same);
    CHECK(same == seed);
    sc::ecs::test::loadAndWalk(same);
  }
  SECTION("changed") {
    sc::ecs::internal::SaveHeader header{};
    std::memcpy(&header, seed.data(), sizeof(header));
    const auto metaAt = static_cast<size_t>(header.metaOffset);
    std::mt19937_64 random{20261101}; // NOLINT(bugprone-random-generator-seed): the same in every run
    int loaded = 0;
    constexpr int ROUNDS = 1500;
    for (int round = 0; round < ROUNDS; ++round) {
      std::vector<std::byte> image = seed;
      const int changes = 1 + static_cast<int>(random() % 4);
      for (int change = 0; change < changes; ++change) {
        // Mostly the numbers of the meta block.
        const size_t at = random() % 4 == 0 ? random() % image.size() : metaAt + (random() % (image.size() - metaAt));
        image[at] = random() % 2 == 0 ? static_cast<std::byte>(random()) : image[at] ^ std::byte{1};
      }
      sc::ecs::test::repairChecksums(image);
      World world;
      if (loadWorld(world, sc::ecs::test::fuzzSchema(), image, sc::io::builtInCodecs(), 0).has_value()) {
        ++loaded;
      }
      sc::ecs::test::loadAndWalk(image);
    }
    // Some of it must have got through, or this tests nothing behind the checksums.
    CHECK(loaded > 0);
    CHECK(loaded < ROUNDS);
  }
}

namespace {

  // As a vector of a math library: a constructor, so nothing reflect could look into.
  class OpaqueVector {
  public:
    OpaqueVector() = default;
    OpaqueVector(float setX, float setY) : x(setX), y(setY) {}
    float x = 0.0f;
    float y = 0.0f;
  };
  class OpaqueVectorSwapped {
  public:
    OpaqueVectorSwapped() = default;
    float y = 0.0f;
    float x = 0.0f;
  };
  class OpaqueUnnamed {
  public:
    OpaqueUnnamed() = default;
    float x = 0.0f;
    float y = 0.0f;
  };
  struct OpaqueOuter {
    int32_t count;
    OpaqueVector position;
  };
  struct OpaqueOuterSwapped {
    int32_t count;
    OpaqueVectorSwapped position;
  };
  struct OpaqueOuterSeen {
    int32_t count;
    OpaqueUnnamed position;
  };

} // namespace

template<>
struct sc::ecs::ReflectedMembers<OpaqueVector> {
  static constexpr std::tuple MEMBERS{&OpaqueVector::x, &OpaqueVector::y};
};
template<>
inline constexpr bool sc::ecs::reflectOnlySize<OpaqueUnnamed> = true;
template<>
struct sc::ecs::ReflectedMembers<OpaqueVectorSwapped> {
  static constexpr std::tuple MEMBERS{&OpaqueVectorSwapped::y, &OpaqueVectorSwapped::x};
};

TEST_CASE("ReflectedMembers says what reflect cannot see into", "[ecs][save]") {
  sc::threading::init();
  SaveSchema before;
  before.reflect<OpaqueOuter>("test/opaque", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<OpaqueOuter>(entity, OpaqueOuter{.count = 1, .position = OpaqueVector{2.0f, 3.0f}});
  const std::vector<std::byte> image = save(from, before);
  World to;

  SECTION("the same loads") {
    REQUIRE(loadWorld(to, before, image).has_value());
    CHECK(std::as_const(to).get<OpaqueOuter>(entity).position.y == 3.0f);
  }
  SECTION("its members changing places is seen, and said") {
    SaveSchema now;
    now.reflect<OpaqueOuterSwapped>("test/opaque", 1);
    const auto loaded = loadWorld(to, now, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().detail.contains("position.x: offset 8, in the save 4"));
  }
  SECTION("without it only its size is seen") {
    SaveSchema now;
    now.reflect<OpaqueOuterSeen>("test/opaque", 1);
    CHECK(loadWorld(to, now, image).error() == LoadError::ComponentMismatch);
    SaveSchema first;
    first.reflect<OpaqueOuterSeen>("test/unseen", 1);
    World source;
    source.emplace<OpaqueOuterSeen>(source.create(), OpaqueOuterSeen{});
    World other;
    CHECK(loadWorld(other, first, save(source, first)).has_value());
  }
  SECTION("as a component itself") {
    SaveSchema own;
    own.reflect<OpaqueVector>("test/own", 1);
    World source;
    const Entity one = source.create();
    source.emplace<OpaqueVector>(one, 4.0f, 5.0f);
    World other;
    REQUIRE(loadWorld(other, own, save(source, own)).has_value());
    CHECK(std::as_const(other).get<OpaqueVector>(one).y == 5.0f);
  }
}

TEST_CASE("a mismatch says what differs, member by member", "[ecs][save]") {
  sc::threading::init();
  SaveSchema before;
  before.reflect<ReflectOuter>("test/reflect", 1);
  World from;
  from.emplace<ReflectOuter>(from.create(), ReflectOuter{});
  const std::vector<std::byte> image = save(from, before);
  World to;

  SECTION("inside a struct") {
    SaveSchema now;
    now.reflect<ReflectOuterChanged>("test/reflect", 1);
    const auto loaded = loadWorld(to, now, image);
    REQUIRE(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().detail.contains("inner.a: offset"));
  }
  SECTION("of an old type") {
    SaveSchema older;
    older.reflect<ReflectBefore>("test/reflect2", 1);
    World source;
    source.emplace<ReflectBefore>(source.create(), 1.0f, 2.0f);
    SaveSchema now;
    now.reflect<ReflectRenamed>("test/reflect2", 2).migrate<ReflectMixed>(1, [](const ReflectMixed &) {
      return ReflectRenamed{};
    });
    const auto loaded = loadWorld(to, now, save(source, older));
    REQUIRE(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().detail.contains("a: not in the save"));
    CHECK(loaded.error().detail.contains("x: only in the save"));
  }
  SECTION("of a global value") {
    SaveSchema first;
    first.global<GlobalFloats>("test/global", 1);
    World source;
    source.setGlobal<GlobalFloats>(1.0f, 2.0f);
    SaveSchema now;
    now.global<GlobalFloatsSwapped>("test/global", 1);
    const auto loaded = loadWorld(to, now, save(source, first));
    REQUIRE(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().detail.contains("y: offset 0, in the save 4"));
  }
}

namespace {

  struct GeneratedInner {
    std::string label;
    int32_t value = 0;
  };
  struct GeneratedUnit {
    std::string name;
    float speed = 0.0f;
    std::vector<int32_t> items;
    std::vector<Entity> friends;
    GeneratedInner inner;
    std::vector<GeneratedInner> inners;
    std::array<std::string, 2> pair;
  };
  struct GeneratedRenamed {
    std::string title;
    float speed = 0.0f;
    std::vector<int32_t> items;
    std::vector<Entity> friends;
    GeneratedInner inner;
    std::vector<GeneratedInner> inners;
    std::array<std::string, 2> pair;
  };
  struct GeneratedOld {
    std::string name;
  };
  struct GeneratedNow {
    std::string name;
    int32_t level = 0;
  };

} // namespace

TEST_CASE("reflect makes the functions of a struct that is not just bytes", "[ecs][save]") {
  sc::threading::init();
  SaveSchema schema;
  schema.reflect<GeneratedUnit>("test/unit", 1);
  schema.skipEntitiesWith<Temporary>();
  World from;
  const Entity entity = from.create();
  const Entity gone = from.create();
  from.emplace<Temporary>(gone);
  from.emplace<GeneratedUnit>(
      entity, GeneratedUnit{.name = "a name that is too long for a small string",
                            .speed = 2.5f,
                            .items = {1, 2, 3},
                            .friends = {gone, entity},
                            .inner = {.label = "inner", .value = 7},
                            .inners = {GeneratedInner{.label = "first", .value = 8}, GeneratedInner{.label = "", .value = 9}},
                            .pair = {"left", "right"}});
  const std::vector<std::byte> image = save(from, schema);
  World to;

  SECTION("all of it comes back, without entities left out") {
    REQUIRE(loadWorld(to, schema, image).has_value());
    const GeneratedUnit &unit = std::as_const(to).get<GeneratedUnit>(entity);
    CHECK(unit.name == "a name that is too long for a small string");
    CHECK(unit.speed == 2.5f);
    CHECK(unit.items == std::vector<int32_t>{1, 2, 3});
    CHECK(unit.friends == std::vector<Entity>{entity});
    CHECK(unit.inner.label == "inner");
    CHECK(unit.inners.size() == 2);
    CHECK(unit.inners[1].value == 9);
    CHECK(unit.pair[1] == "right");
  }
  SECTION("a member renamed without a new version is refused") {
    SaveSchema now;
    now.reflect<GeneratedRenamed>("test/unit", 1);
    now.skipEntitiesWith<Temporary>();
    const auto loaded = loadWorld(to, now, image);
    CHECK(loaded.error() == LoadError::ComponentMismatch);
    CHECK(loaded.error().savedHash != 0);
  }
  SECTION("unless it is accepted") {
    SaveSchema now;
    auto rules = now.reflect<GeneratedRenamed>("test/unit", 1);
    now.skipEntitiesWith<Temporary>();
    World first;
    const auto refused = loadWorld(first, now, image);
    rules.acceptHash(refused.error().savedHash);
    REQUIRE(loadWorld(to, now, image).has_value());
    CHECK(std::as_const(to).get<GeneratedRenamed>(entity).title.starts_with("a name"));
  }
  SECTION("not a size in a damaged save") {
    SaveSchema forged;
    forged.custom<GeneratedOld>(
        "test/forged", 1,
        [](const GeneratedOld &, sc::ecs::SaveWriter &writer) { writer.put<uint64_t>(uint64_t{1} << 60); },
        [](sc::ecs::SaveReader &) { return GeneratedOld{}; });
    World source;
    source.emplace<GeneratedOld>(source.create());
    SaveSchema generated;
    generated.reflect<GeneratedOld>("test/forged", 1).acceptHash(0);
    World other;
    CHECK(loadWorld(other, generated, save(source, forged)).error() == LoadError::Damaged);
  }
}

TEST_CASE("readOlder reads older versions of what reflect makes functions for", "[ecs][save]") {
  sc::threading::init();
  SaveSchema old;
  old.reflect<GeneratedOld>("test/level", 1);
  World from;
  const Entity entity = from.create();
  from.emplace<GeneratedOld>(entity, GeneratedOld{.name = "old"});
  const std::vector<std::byte> image = save(from, old);
  World to;

  SECTION("through its function") {
    SaveSchema now;
    now.reflect<GeneratedNow>("test/level", 2).readOlder<GeneratedOld>(1, [](GeneratedOld before) {
      return GeneratedNow{.name = std::move(before.name), .level = 5};
    });
    REQUIRE(loadWorld(to, now, image).has_value());
    CHECK(std::as_const(to).get<GeneratedNow>(entity).name == "old");
    CHECK(std::as_const(to).get<GeneratedNow>(entity).level == 5);
  }
  SECTION("without one it is damage, naming the component") {
    SaveSchema now;
    now.reflect<GeneratedNow>("test/level", 2);
    const auto loaded = loadWorld(to, now, image);
    CHECK(loaded.error() == LoadError::Damaged);
    CHECK(loaded.error().name == "test/level");
  }
  SECTION("not for what is just bytes") {
    SaveSchema now;
    auto rules = now.reflect<ReflectBefore>("test/bytes", 1);
    CHECK_THROWS_AS(rules.readOlder<ReflectBefore>(0, [](ReflectBefore value) { return value; }), std::logic_error);
  }
}
