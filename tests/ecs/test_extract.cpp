#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <atomic>
#include <mutex>
#include <set>
#include <optional>
#include <span>

#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

#include "sc/ecs/extract.hpp"
#include "sc/ecs/scheduler.hpp"
#include "sc/threading/threading.hpp"

namespace {

  using sc::ecs::Entity;
  using sc::ecs::Extractor;
  using sc::ecs::PAGE_SIZE;
  using sc::ecs::World;

  struct Position {
    float x;
    float y;
  };
  struct Velocity {
    float x;
  };
  struct Marked {};
  struct Own {
    int32_t value;
  };

  std::vector<Entity> fill(World &world, uint32_t count = (3 * PAGE_SIZE) + 100) {
    std::vector<Entity> entities;
    for (uint32_t i = 0; i < count; ++i) {
      const Entity entity = world.create();
      world.emplace<Position>(entity, static_cast<float>(i), 1.0f);
      if (i % 2 == 0) {
        world.emplace<Velocity>(entity, 2.0f);
      }
      if (i % 64 == 0) {
        world.emplace<Marked>(entity);
      }
      entities.push_back(entity);
    }
    return entities;
  }

  // Everything the target has of these is what the source has, and nothing else.
  void checkSame(World &from, World &to) {
    size_t seen = 0;
    bool same = true;
    from.each<Position>([&](Entity entity, const Position &position) {
      ++seen;
      same = same && to.valid(entity) && to.contains<Position>(entity) &&
             std::as_const(to).get<Position>(entity).x == position.x;
      same = same && to.contains<Velocity>(entity) == from.contains<Velocity>(entity);
      same = same && to.contains<Marked>(entity) == from.contains<Marked>(entity);
    });
    size_t seenThere = 0;
    to.each<Position>([&](Entity entity, const Position &) {
      ++seenThere;
      same = same && from.valid(entity) && from.contains<Position>(entity);
    });
    CHECK(same);
    CHECK(seen == seenThere);
  }

  using All = Extractor<Position, Velocity, Marked>;

} // namespace

TEST_CASE("an extract makes the target what the world holds", "[ecs][extract]") {
  sc::threading::init();
  World from;
  std::vector<Entity> entities = fill(from);
  const bool tracked = GENERATE(false, true);
  if (tracked) {
    from.trackChanges<Position>();
    from.trackChanges<Velocity>();
    from.trackChanges<Marked>();
  }
  World to;
  All extractor{to};
  extractor.extract(from);
  checkSame(from, to);

  SECTION("what is written") {
    from.get<Position>(entities[5]).x = 77.0f;
    extractor.extract(from);
    CHECK(std::as_const(to).get<Position>(entities[5]).x == 77.0f);
    checkSame(from, to);
  }
  SECTION("what is added and removed") {
    from.emplace<Velocity>(entities[1], 5.0f);
    from.erase<Velocity>(entities[0]);
    extractor.extract(from);
    CHECK(to.contains<Velocity>(entities[1]));
    CHECK(std::as_const(to).get<Velocity>(entities[1]).x == 5.0f);
    CHECK_FALSE(to.contains<Velocity>(entities[0]));
    checkSame(from, to);
  }
  SECTION("what is destroyed is invalid there, and new indices come along") {
    from.destroy(entities[9]);
    const Entity again = from.create();
    from.emplace<Position>(again, 3.0f, 3.0f);
    extractor.extract(from);
    CHECK_FALSE(to.valid(entities[9]));
    CHECK(to.valid(again));
    CHECK(std::as_const(to).get<Position>(again).x == 3.0f);
    checkSame(from, to);
  }
  SECTION("new pages") {
    fill(from, 2 * PAGE_SIZE);
    extractor.extract(from);
    checkSame(from, to);
  }
  SECTION("pages that empty and come back") {
    from.destroy(std::span<const Entity>{entities});
    extractor.extract(from);
    size_t left = 0;
    to.each<Position>([&](const Position &) { ++left; });
    CHECK(left == 0);
    entities = fill(from);
    extractor.extract(from);
    checkSame(from, to);
  }
  SECTION("on one thread as well") {
    from.get<Position>(entities[5]).x = 77.0f;
    extractor.extract(from, 0);
    checkSame(from, to);
  }
}

TEST_CASE("an extract copies only what changed", "[ecs][extract]") {
  sc::threading::init();
  World from;
  from.trackChanges<Position>();
  const std::vector<Entity> entities = fill(from);
  World to;
  Extractor<Position> extractor{to};
  extractor.extract(from);
  const size_t all = extractor.copiedBytes();
  CHECK(all != 0);

  extractor.extract(from);
  CHECK(extractor.copiedBytes() == 0);
  from.get<Position>(entities[0]).x = 5.0f;
  extractor.extract(from);
  CHECK(extractor.copiedBytes() == 64 * sizeof(Position));
  CHECK(std::as_const(to).get<Position>(entities[0]).x == 5.0f);
}

TEST_CASE("an extract copies all of a column that does not track", "[ecs][extract]") {
  sc::threading::init();
  World from;
  const std::vector<Entity> entities = fill(from);
  World to;
  Extractor<Position> extractor{to};
  extractor.extract(from);
  const size_t all = extractor.copiedBytes();
  extractor.extract(from);
  CHECK(extractor.copiedBytes() == all);
}

TEST_CASE("two targets taken in turns hold the last two ticks", "[ecs][extract]") {
  sc::threading::init();
  World from;
  from.trackChanges<Position>();
  const std::vector<Entity> entities = fill(from);
  std::array<World, 2> worlds;
  std::array<Extractor<Position>, 2> extractors{Extractor<Position>{worlds[0]}, Extractor<Position>{worlds[1]}};
  size_t next = 0;
  for (int tick = 1; tick <= 20; ++tick) {
    from.get<Position>(entities[tick % 7]).x = static_cast<float>(tick);
    from.get<Position>(entities[3]).y = static_cast<float>(tick);
    extractors[next].extract(from);
    const World &current = worlds[next];
    CHECK(current.get<Position>(entities[3]).y == static_cast<float>(tick));
    CHECK(current.get<Position>(entities[tick % 7]).x == static_cast<float>(tick));
    if (tick != 1) {
      CHECK(worlds[1 - next].get<Position>(entities[3]).y == static_cast<float>(tick - 1));
    }
    next = 1 - next;
  }
}

TEST_CASE("what the target has of its own stays", "[ecs][extract]") {
  sc::threading::init();
  World from;
  const std::vector<Entity> entities = fill(from);
  World to;
  Extractor<Position> extractor{to};
  extractor.extract(from);
  to.emplace<Own>(entities[4], 9);
  from.get<Position>(entities[4]).x = 1.5f;
  extractor.extract(from);
  CHECK(std::as_const(to).get<Own>(entities[4]).value == 9);
  CHECK(std::as_const(to).get<Position>(entities[4]).x == 1.5f);
}

TEST_CASE("a target that makes entities or follows another is refused", "[ecs][extract]") {
  sc::threading::init();
  World from;
  fill(from);
  World to;
  Extractor<Position> extractor{to};

  SECTION("its own page") {
    static_cast<void>(to.create());
    CHECK_THROWS_AS(extractor.extract(from), std::logic_error);
  }
  SECTION("its own after the first one") {
    extractor.extract(from);
    static_cast<void>(to.create());
    CHECK_THROWS_AS(extractor.extract(from), std::logic_error);
  }
  SECTION("another world") {
    extractor.extract(from);
    World other;
    fill(other, 10);
    CHECK_THROWS_AS(extractor.extract(other), std::logic_error);
  }
}

TEST_CASE("the same world after a new one at its place copies all of it", "[ecs][extract]") {
  sc::threading::init();
  std::optional<World> from;
  from.emplace();
  from->trackChanges<Position>();
  fill(*from);
  from->advanceTick(5000);
  World to;
  Extractor<Position> extractor{to};
  extractor.extract(*from);
  from.emplace();
  from->trackChanges<Position>();
  const std::vector<Entity> entities = fill(*from);
  from->get<Position>(entities[0]).x = 77.0f;
  from->advanceTick(6000);
  extractor.extract(*from);
  CHECK(std::as_const(to).get<Position>(entities[0]).x == 77.0f);
}

TEST_CASE("alive of a target is what the world had", "[ecs][extract]") {
  sc::threading::init();
  World from;
  std::vector<Entity> entities = fill(from);
  World to;
  Extractor<Position> extractor{to};
  extractor.extract(from);
  CHECK(to.alive() == from.alive());
  from.destroy(std::span<const Entity>{entities}.first(100));
  CHECK(to.alive() == entities.size());
  extractor.extract(from);
  CHECK(to.alive() == entities.size() - 100);
}

TEST_CASE("hooks of a target run for what comes and goes", "[ecs][extract]") {
  sc::threading::init();
  World from;
  const bool tracked = GENERATE(false, true);
  if (tracked) {
    from.trackChanges<Position>();
  }
  std::vector<Entity> entities = fill(from);
  World to;
  std::mutex mutex;
  std::vector<Entity> added;
  std::vector<std::pair<Entity, float>> removed;
  to.onAdd<Position>([&](Entity entity, const Position &position) {
    const std::scoped_lock lock{mutex};
    CHECK(to.valid(entity));
    CHECK(position.x == std::as_const(from).get<Position>(entity).x);
    added.push_back(entity);
  });
  to.onRemove<Position>([&](Entity entity, const Position &position) {
    const std::scoped_lock lock{mutex};
    CHECK(to.valid(entity));
    removed.emplace_back(entity, position.x);
  });
  Extractor<Position> extractor{to};
  extractor.extract(from);
  CHECK(added.size() == entities.size());
  CHECK(std::set<Entity>(added.begin(), added.end()) == std::set<Entity>(entities.begin(), entities.end()));
  CHECK(removed.empty());
  added.clear();

  SECTION("nothing, for what only changed") {
    from.get<Position>(entities[5]).x = 9.0f;
    extractor.extract(from);
    CHECK(added.empty());
    CHECK(removed.empty());
    CHECK(std::as_const(to).get<Position>(entities[5]).x == 9.0f);
  }
  SECTION("a component that goes and comes") {
    const float x = std::as_const(from).get<Position>(entities[7]).x;
    from.erase<Position>(entities[7]);
    extractor.extract(from);
    REQUIRE(removed.size() == 1);
    CHECK(removed[0].first == entities[7]);
    CHECK(removed[0].second == x);
    CHECK(added.empty());
    from.emplace<Position>(entities[7], 4.0f, 4.0f);
    extractor.extract(from);
    CHECK(added == std::vector<Entity>{entities[7]});
    CHECK(removed.size() == 1);
  }
  SECTION("another entity in the slot of one that went, which the masks do not show") {
    const Entity old = entities[3];
    from.destroy(old);
    const Entity again = from.create();
    REQUIRE(sc::ecs::indexOf(again) == sc::ecs::indexOf(old));
    REQUIRE(again != old);
    from.emplace<Position>(again, 123.0f, 1.0f);
    extractor.extract(from);
    REQUIRE(removed.size() == 1);
    CHECK(removed[0].first == old);
    CHECK(added == std::vector<Entity>{again});
    CHECK(std::as_const(to).get<Position>(again).x == 123.0f);
    CHECK_FALSE(to.valid(old));
  }
  SECTION("a page that empties") {
    from.destroy(std::span<const Entity>{entities});
    extractor.extract(from);
    CHECK(removed.size() == entities.size());
    CHECK(added.empty());
  }
}

TEST_CASE("components of the target go with their entity", "[ecs][extract]") {
  sc::threading::init();
  World from;
  std::vector<Entity> entities = fill(from);
  World to;
  std::vector<int32_t> freed;
  to.onRemove<Own>([&](Entity, const Own &own) { freed.push_back(own.value); });
  Extractor<Position> extractor{to};
  extractor.extract(from);
  to.emplace<Own>(entities[3], 33);
  to.emplace<Own>(entities[4], 44);

  SECTION("not for what only changed") {
    from.get<Position>(entities[3]).x = 9.0f;
    extractor.extract(from);
    CHECK(to.contains<Own>(entities[3]));
    CHECK(freed.empty());
  }
  SECTION("with its onRemove hook") {
    from.destroy(entities[3]);
    extractor.extract(from);
    CHECK(freed == std::vector<int32_t>{33});
    CHECK(to.contains<Own>(entities[4]));
    size_t left = 0;
    to.each<Own>([&](const Own &) { ++left; });
    CHECK(left == 1);
  }
  SECTION("so that a new entity in the slot does not get it") {
    from.destroy(entities[3]);
    const Entity again = from.create();
    REQUIRE(sc::ecs::indexOf(again) == sc::ecs::indexOf(entities[3]));
    from.emplace<Position>(again, 1.0f, 1.0f);
    extractor.extract(from);
    CHECK_FALSE(to.contains<Own>(again));
  }
}

TEST_CASE("a hook of a target may give its entity a component of its own", "[ecs][extract]") {
  sc::threading::init();
  World from;
  const std::vector<Entity> entities = fill(from);
  World to;
  to.onAdd<Position>([&](Entity entity, const Position &) { to.emplace<Own>(entity, 1); });
  Extractor<Position> extractor{to};
  extractor.extract(from);
  bool all = true;
  for (const Entity entity: entities) {
    all = all && to.contains<Own>(entity);
  }
  CHECK(all);
}

TEST_CASE("a write the ticks do not show is found in a debug build", "[ecs][extract]") {
  sc::threading::init();
  World from;
  from.trackChanges<Position>();
  const std::vector<Entity> entities = fill(from, 10);
  World to;
  Extractor<Position> extractor{to};
  extractor.extract(from);
  extractor.extract(from);

  SECTION("through a reference kept from before an extract") {
    auto &kept = from.get<Position>(entities[3]);
    extractor.extract(from);
    kept.x = 99.0f;
#ifndef NDEBUG
    CHECK_THROWS_AS(extractor.extract(from), std::logic_error);
    // The next one copies all of it.
    extractor.extract(from);
    CHECK(std::as_const(to).get<Position>(entities[3]).x == 99.0f);
#else
    extractor.extract(from);
    CHECK(std::as_const(to).get<Position>(entities[3]).x != 99.0f);
#endif
  }
  SECTION("in the target") {
    to.get<Position>(entities[3]).x = 99.0f;
#ifndef NDEBUG
    CHECK_THROWS_AS(extractor.extract(from), std::logic_error);
#else
    extractor.extract(from);
    CHECK(std::as_const(to).get<Position>(entities[3]).x == 99.0f);
#endif
  }
  SECTION("not for what the ticks show") {
    from.get<Position>(entities[3]).x = 99.0f;
    extractor.extract(from);
    CHECK(std::as_const(to).get<Position>(entities[3]).x == 99.0f);
  }
}

TEST_CASE("a column that does not track is not compared, it is copied", "[ecs][extract]") {
  sc::threading::init();
  World from;
  const std::vector<Entity> entities = fill(from, 10);
  World to;
  Extractor<Position> extractor{to};
  extractor.extract(from);
  to.get<Position>(entities[3]).x = 99.0f;
  extractor.extract(from);
  CHECK(std::as_const(to).get<Position>(entities[3]).x == 3.0f);
}

TEST_CASE("warm fetches the memory of the next extract", "[ecs][extract]") {
  sc::threading::init();
  World from;
  const bool tracked = GENERATE(false, true);
  if (tracked) {
    from.trackChanges<Position>();
    from.trackChanges<Velocity>();
    from.trackChanges<Marked>();
  }
  std::vector<Entity> entities = fill(from);
  World to;
  All extractor{to};

  SECTION("and takes on nothing else") {
    extractor.warm(from).get();
    CHECK(to.pageCount() == 0);
    CHECK(to.alive() == 0);
    CHECK(to.column<Position>().pages() == 4);
    CHECK(to.column<Position>().spares() == 0);
    size_t seen = 0;
    to.each<Position>([&](const Position &) { ++seen; });
    CHECK(seen == 0);
    extractor.extract(from);
    checkSame(from, to);
    CHECK(to.alive() == from.alive());
  }
  SECTION("with hooks that run once") {
    std::atomic<size_t> added{0};
    to.onAdd<Position>([&](Entity, const Position &) { added.fetch_add(1, std::memory_order_relaxed); });
    extractor.warm(from).get();
    CHECK(added.load() == 0);
    extractor.extract(from);
    CHECK(added.load() == entities.size());
  }
  SECTION("of what came after the first one, without changing what is there") {
    extractor.extract(from);
    const std::vector<Entity> more = fill(from, 2 * PAGE_SIZE);
    extractor.warm(from).get();
    CHECK(to.valid(entities[0]));
    // The first of them lies in a page the target has, where it looks valid all along.
    CHECK_FALSE(to.valid(more.back()));
    from.get<Position>(entities[0]).x = 55.0f;
    extractor.extract(from);
    CHECK(to.valid(more.back()));
    CHECK(std::as_const(to).get<Position>(entities[0]).x == 55.0f);
    checkSame(from, to);
  }
  SECTION("of pages gone again by the extract") {
    extractor.warm(from).get();
    from.destroy(std::span<const Entity>{entities});
    extractor.extract(from);
    size_t left = 0;
    to.each<Position>([&](const Position &) { ++left; });
    CHECK(left == 0);
    entities = fill(from);
    extractor.extract(from);
    checkSame(from, to);
  }
  SECTION("twice") {
    extractor.warm(from).get();
    extractor.warm(from).get();
    extractor.extract(from);
    checkSame(from, to);
  }
  SECTION("a job that never runs holds nothing up once it is gone") {
    {
      auto job = extractor.warmJob(from);
    }
    extractor.extract(from);
    checkSame(from, to);
  }
  SECTION("an extract does not wait for all of it") {
    auto task = extractor.warm(from);
    extractor.extract(from);
    checkSame(from, to);
    task.get();
    extractor.extract(from);
    checkSame(from, to);
  }
}

TEST_CASE("the destructor waits for a warm", "[ecs][extract]") {
  sc::threading::init();
  World from;
  fill(from);
  World to;
  auto task = [&] {
    All extractor{to};
    return extractor.warm(from);
  }();
  task.get();
  CHECK(to.pageCount() == 0);
}

TEST_CASE("a target that makes entities and was warmed keeps them", "[ecs][extract]") {
  sc::threading::init();
  World from;
  fill(from);
  World to;
  const Entity own = to.create();
  Extractor<Position> extractor{to};
  // Its own page in the same place keeps its generations.
  to.destroy(own);
  const Entity again = to.create();
  extractor.warm(from).get();
  CHECK(to.valid(again));
  CHECK_FALSE(to.valid(own));
  CHECK_THROWS_AS(extractor.extract(from), std::logic_error);
}
