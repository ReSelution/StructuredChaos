#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "sc/ecs/inherit.hpp"
#include "sc/ecs/prefab.hpp"
#include "sc/ecs/relation.hpp"
#include "sc/ecs/scheduler.hpp"
#include "sc/threading/threading.hpp"

namespace {

  using sc::ecs::ChildOf;
  using sc::ecs::Children;
  using sc::ecs::Commands;
  using sc::ecs::Entity;
  using sc::ecs::instantiate;
  using sc::ecs::Parent;
  using sc::ecs::World;

  struct Mesh {
    int32_t id;
  };
  struct Aim {
    Entity at;
  };
  struct Tag {};
  struct NotNamed {};
  struct Inner {
    int32_t weight;
    Entity link;
  };
  // Everywhere reflect looks.
  struct Nested {
    Inner inner;
    std::array<Entity, 2> pair;
    Entity plain[2];
    std::vector<Entity> list;
    std::vector<Inner> inners;
    std::string name;
    std::vector<bool> flags;
  };
  class Named {
  public:
    Entity link;
    Named() = default;
    explicit Named(Entity entity) : link(entity) {}
  };
  struct Throws {
    int32_t value;
    Throws(int32_t v) : value(v) {} // NOLINT(google-explicit-constructor)
    Throws(const Throws &other) : value(other.value) {
      if (value < 0) {
        throw std::runtime_error("copy");
      }
    }
  };

  // A tank and a turret that name each other, and one outside the group.
  struct Group {
    Entity tank;
    Entity turret;
    Entity outside;
    std::array<Entity, 2> entities;
  };
  Group makeGroup(World &world) {
    Group group{};
    group.tank = world.create();
    group.turret = world.create();
    group.outside = world.create();
    group.entities = {group.tank, group.turret};
    world.emplace<Mesh>(group.tank, 1);
    world.emplace<Mesh>(group.turret, 2);
    world.emplace<Aim>(group.tank, group.turret);
    world.emplace<Aim>(group.turret, group.outside);
    return group;
  }

} // namespace

template<>
inline constexpr bool sc::ecs::reflectOnlySize<Throws> = true;

template<>
struct sc::ecs::ReflectedMembers<Named> {
  static constexpr auto MEMBERS = std::tuple{&Named::link};
};

TEST_CASE("a group is copied with its handles", "[ecs][prefab]") {
  World world;
  const Group group = makeGroup(world);
  std::array<Entity, 2> made{};
  instantiate<Mesh, Aim>(world, group.entities, made);

  CHECK(made[0] != group.tank);
  CHECK(made[1] != group.turret);
  CHECK(std::as_const(world).get<Mesh>(made[0]).id == 1);
  CHECK(std::as_const(world).get<Mesh>(made[1]).id == 2);
  CHECK(std::as_const(world).get<Aim>(made[0]).at == made[1]);
  CHECK(std::as_const(world).get<Aim>(made[1]).at == group.outside);
  // The group stays what it was.
  CHECK(std::as_const(world).get<Aim>(group.tank).at == group.turret);
}

TEST_CASE("what is not named is not copied", "[ecs][prefab]") {
  World world;
  const Group group = makeGroup(world);
  world.emplace<NotNamed>(group.tank);
  world.emplace<Tag>(group.turret);
  std::array<Entity, 2> made{};
  instantiate<Mesh, Tag>(world, group.entities, made);
  CHECK_FALSE(world.contains<NotNamed>(made[0]));
  CHECK_FALSE(world.contains<Aim>(made[0]));
  CHECK_FALSE(world.contains<Tag>(made[0]));
  CHECK(world.contains<Tag>(made[1]));
}

TEST_CASE("handles are found wherever reflect looks", "[ecs][prefab]") {
  World world;
  const Entity first = world.create();
  const Entity second = world.create();
  const Entity outside = world.create();
  Nested nested{};
  nested.inner = {.weight = 7, .link = second};
  nested.pair = {second, outside};
  nested.plain[0] = outside;
  nested.plain[1] = first;
  nested.list = {first, outside, second};
  nested.inners = {{.weight = 1, .link = first}, {.weight = 2, .link = outside}};
  nested.name = "tank";
  nested.flags = {true};
  world.emplace<Nested>(first, nested);
  world.emplace<Named>(second, first);

  const std::array group{first, second};
  std::array<Entity, 2> made{};
  instantiate<Nested, Named>(world, group, made);

  const Nested &copy = std::as_const(world).get<Nested>(made[0]);
  CHECK(copy.inner.weight == 7);
  CHECK(copy.inner.link == made[1]);
  CHECK(copy.pair == std::array{made[1], outside});
  CHECK(copy.plain[0] == outside);
  CHECK(copy.plain[1] == made[0]);
  CHECK(copy.list == std::vector{made[0], outside, made[1]});
  CHECK(copy.inners[0].link == made[0]);
  CHECK(copy.inners[1].link == outside);
  CHECK(copy.name == "tank");
  CHECK(std::as_const(world).get<Named>(made[1]).link == made[0]);
}

TEST_CASE("a handle of an entity that was in the slot before stays", "[ecs][prefab]") {
  World world;
  const Entity old = world.create();
  world.destroy(old);
  const Entity prefab = world.create();
  REQUIRE(sc::ecs::indexOf(prefab) == sc::ecs::indexOf(old));
  world.emplace<Aim>(prefab, old);
  const std::array group{prefab};
  std::array<Entity, 1> made{};
  instantiate<Aim>(world, group, made);
  CHECK(std::as_const(world).get<Aim>(made[0]).at == old);
}

TEST_CASE("relate makes the lists of what a group copies", "[ecs][prefab]") {
  World world;
  sc::ecs::relate<ChildOf>(world, sc::ecs::Cascade::Destroy);
  const Entity body = world.create();
  const Entity arm = world.create();
  const Entity leg = world.create();
  const Entity outside = world.create();
  world.emplace<Parent>(arm, body);
  world.emplace<Parent>(leg, body);
  world.emplace<Parent>(body, outside);

  const std::array group{body, arm, leg};
  std::array<Entity, 3> made{};
  instantiate<Parent>(world, group, made);

  CHECK(std::as_const(world).get<Children>(made[0]).sources == std::vector{made[1], made[2]});
  CHECK(std::as_const(world).get<Children>(outside).sources == std::vector{body, made[0]});
  CHECK(std::as_const(world).get<Children>(body).sources == std::vector{arm, leg});

  world.destroy(made[0]);
  CHECK_FALSE(world.valid(made[1]));
  CHECK_FALSE(world.valid(made[2]));
  CHECK(world.valid(arm));
}

TEST_CASE("a copy of a group may inherit from it afterwards", "[ecs][prefab]") {
  World world;
  const Group group = makeGroup(world);
  std::array<Entity, 2> made{};
  instantiate<Aim>(world, group.entities, made);
  for (size_t i = 0; i < made.size(); ++i) {
    world.emplace<sc::ecs::InheritsFrom>(made[i], group.entities[i]);
  }
  CHECK(sc::ecs::inheritedOf<Mesh>(world, made[1])->id == 2);
  CHECK(std::as_const(world).get<Aim>(made[0]).at == made[1]);
}

TEST_CASE("hooks find all entities of the group", "[ecs][prefab]") {
  World world;
  const Group group = makeGroup(world);
  bool valid = true;
  world.onAdd<Aim>([&](Entity, const Aim &aim) { valid = valid && world.valid(aim.at); });
  std::array<Entity, 2> made{};
  instantiate<Aim>(world, group.entities, made);
  CHECK(valid);
}

TEST_CASE("nothing is left of a group that throws", "[ecs][prefab]") {
  World world;
  const Entity first = world.create();
  const Entity second = world.create();
  world.emplace<Mesh>(first, 1);
  world.emplace<Throws>(second, 1);
  // Past the emplace, which copies nothing that throws: only this one does.
  world.get<Throws>(second).value = -1;
  const size_t before = world.alive();
  const std::array group{first, second};
  std::array<Entity, 2> made{};
  CHECK_THROWS_AS((instantiate<Mesh, Throws>(world, group, made)), std::runtime_error);
  CHECK(world.alive() == before);
  CHECK_FALSE(world.valid(made[0]));
  CHECK_FALSE(world.valid(made[1]));
}

TEST_CASE("a system copies a group through Commands", "[ecs][prefab]") {
  sc::threading::init();
  World world;
  const Group group = makeGroup(world);
  sc::ecs::Scheduler scheduler;
  std::array<Entity, 2> made{};
  scheduler.add([&](sc::ecs::Query<const Mesh, const Aim> query, Commands commands) {
    instantiate<Mesh, Aim>(query, commands, group.entities, made);
    // Exists, without its components until the stage is over.
    CHECK(world.valid(made[0]));
    CHECK_FALSE(world.contains<Mesh>(made[0]));
  });
  scheduler.run(world);
  CHECK(std::as_const(world).get<Mesh>(made[0]).id == 1);
  CHECK(std::as_const(world).get<Aim>(made[0]).at == made[1]);
  CHECK(std::as_const(world).get<Aim>(made[1]).at == group.outside);
}

TEST_CASE("the threads of a parallel loop copy groups next to each other", "[ecs][prefab]") {
  sc::threading::init();
  struct Spawner {
    uint32_t place;
  };
  static constexpr uint32_t COUNT = 5000;
  World world;
  sc::ecs::relate<ChildOf>(world, sc::ecs::Cascade::Destroy);
  const Entity outside = world.create();
  const Entity body = world.create();
  const Entity arm = world.create();
  world.emplace<Mesh>(body, 1);
  world.emplace<Aim>(body, arm);
  world.emplace<Mesh>(arm, 2);
  world.emplace<Aim>(arm, outside);
  world.emplace<Parent>(arm, body);
  for (uint32_t place = 0; place < COUNT; ++place) {
    world.emplace<Spawner>(world.create(), place);
  }

  const std::array group{body, arm};
  std::vector<std::array<Entity, 2>> made(COUNT);
  sc::ecs::Scheduler scheduler;
  scheduler.addParallel(
      [&](Commands commands, sc::ecs::Query<const Mesh, const Aim, const Parent> query, const Spawner &spawner) {
        instantiate<Mesh, Aim, Parent>(query, commands, group, made[spawner.place]);
      });
  scheduler.run(world);

  std::set<Entity> distinct;
  bool same = true;
  for (const std::array<Entity, 2> &copy: made) {
    distinct.insert(copy.begin(), copy.end());
    same = same && std::as_const(world).get<Mesh>(copy[0]).id == 1 && std::as_const(world).get<Mesh>(copy[1]).id == 2;
    same = same && std::as_const(world).get<Aim>(copy[0]).at == copy[1];
    same = same && std::as_const(world).get<Aim>(copy[1]).at == outside;
    same = same && std::as_const(world).get<Parent>(copy[1]).target == copy[0];
    same = same && std::as_const(world).get<Children>(copy[0]).sources == std::vector{copy[1]};
  }
  CHECK(same);
  CHECK(distinct.size() == size_t{COUNT} * 2);
  // Nothing of the copies in the group they came from.
  CHECK(std::as_const(world).get<Children>(body).sources == std::vector{arm});
}
