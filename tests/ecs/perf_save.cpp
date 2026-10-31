// Not a test: how long a save holds the game up, how long the rest takes and
// how big it gets. Run a release build by hand:
//
//   ./build-release/tests/perf_ecs_save [entities in millions] [directory to write to]

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <print>
#include <random>
#include <vector>

#include "sc/ecs/save.hpp"
#include "sc/io/codec.hpp"
#include "sc/threading/threading.hpp"

namespace {

  using sc::ecs::Entity;
  using sc::ecs::SaveSchema;
  using sc::ecs::World;
  using sc::ecs::WorldSaver;

  struct Transform {
    float position[3];
    float rotation[4];
    float scale[3];
  };
  struct Velocity {
    float x;
    float y;
    float z;
  };
  struct Health {
    int32_t value;
    int32_t max;
  };
  struct Target {
    Entity entity;
  };
  struct Npc {
    int32_t important;
  };

  using Clock = std::chrono::steady_clock;

  double millisSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  }

  template<typename Function>
  double medianMillis(int runs, Function &&function) {
    std::vector<double> times;
    for (int run = 0; run < runs; ++run) {
      const Clock::time_point start = Clock::now();
      function();
      times.push_back(millisSince(start));
    }
    std::ranges::sort(times);
    return times[times.size() / 2];
  }

  void fill(World &world, size_t count) {
    std::mt19937 generator(7); // NOLINT(bugprone-random-generator-seed)
    std::normal_distribution<float> step(0.0f, 1.0f);
    std::uniform_int_distribution<int> percent(0, 99);
    std::vector<Entity> entities(count);
    float x = 0.0f;
    float z = 0.0f;
    for (size_t i = 0; i < count; ++i) {
      const Entity entity = world.create();
      entities[i] = entity;
      x += step(generator);
      z += step(generator);
      world.emplace<Transform>(
          entity,
          Transform{.position = {x, 0.0f, z}, .rotation = {0.0f, 0.0f, 0.0f, 1.0f}, .scale = {1.0f, 1.0f, 1.0f}});
      world.emplace<Velocity>(entity, step(generator), 0.0f, step(generator));
      world.emplace<Health>(entity, percent(generator) < 10 ? percent(generator) : 100, 100);
      if (i % 2 == 0) {
        world.emplace<Target>(entity, entities[i - (i % 8)]);
      }
      if (i % 4 == 0) {
        world.emplace<Npc>(entity, i % 8 == 0 ? 1 : 0);
      }
    }
  }

  void measure(const char *title, World &world, const SaveSchema &schema, const sc::io::Codec &codec) {
    WorldSaver saver{schema, codec};
    static_cast<void>(saver.snapshot(world));
    const double snapshot = medianMillis(7, [&] { static_cast<void>(saver.snapshot(world)); });
    double write = 0.0;
    std::vector<std::byte> image;
    std::vector<double> writes;
    for (int run = 0; run < 5; ++run) {
      static_cast<void>(saver.snapshot(world));
      const Clock::time_point start = Clock::now();
      image.resize(saver.maxImageBytes());
      image.resize(saver.writeTo(image));
      writes.push_back(millisSince(start));
    }
    std::ranges::sort(writes);
    write = writes[writes.size() / 2];
    const double load = medianMillis(5, [&] {
      World loaded;
      if (!sc::ecs::loadWorld(loaded, schema, image).has_value()) {
        std::abort();
      }
    });
    std::println("{:<28} snapshot {:7.2f} ms | write {:8.2f} ms | load {:7.2f} ms | {:8.2f} MB", title, snapshot, write,
                 load, static_cast<double>(image.size()) / 1e6);
  }

  // How long snapshot holds the game up with SaveCopy::Changed, by the share of
  // the entities written since the last one, and what tracking costs a loop.
  void measureChanged(size_t count) {
    World world;
    world.trackChanges<Transform>();
    world.trackChanges<Velocity>();
    world.trackChanges<Health>();
    world.trackChanges<Target>();
    world.trackChanges<Npc>();
    fill(world, count);
    SaveSchema schema;
    schema.bytes<Transform>("perf/transform", 1);
    schema.bytes<Velocity>("perf/velocity", 1);
    schema.bytes<Health>("perf/health", 1);
    schema.bytes<Target>("perf/target", 1);
    schema.bytes<Npc>("perf/npc", 1);
    WorldSaver saver{schema, sc::io::defaultCodec()};
    static_cast<void>(saver.snapshot(world));
    std::vector<Entity> entities;
    world.each<Transform>([&](Entity entity, const Transform &) { entities.push_back(entity); });
    std::mt19937 generator(9); // NOLINT(bugprone-random-generator-seed)
    std::ranges::shuffle(entities, generator);
    const auto measureShare = [&](const char *title, size_t writes) {
      std::vector<double> times;
      for (int run = 0; run < 9; ++run) {
        for (size_t i = 0; i < writes; ++i) {
          world.get<Transform>(entities[i]).position[1] += 1.0f;
        }
        const Clock::time_point start = Clock::now();
        static_cast<void>(saver.snapshot(world, sc::ecs::SaveCopy::Changed));
        times.push_back(millisSince(start));
      }
      std::ranges::sort(times);
      std::println("Changed, {:<20} snapshot {:7.2f} ms | {:8.2f} MB copied", title, times[times.size() / 2],
                   static_cast<double>(saver.copiedBytes()) / 1e6);
    };
    measureShare("nothing written", 0);
    measureShare("0.01 % written", count / 10'000);
    measureShare("0.1 % written", count / 1'000);
    measureShare("1 % written", count / 100);
    measureShare("10 % written", count / 10);
    std::vector<double> times;
    for (int run = 0; run < 9; ++run) {
      world.each<Transform>([](Transform &transform) { transform.position[1] += 1.0f; });
      const Clock::time_point start = Clock::now();
      static_cast<void>(saver.snapshot(world, sc::ecs::SaveCopy::Changed));
      times.push_back(millisSince(start));
    }
    std::ranges::sort(times);
    std::println("Changed, {:<20} snapshot {:7.2f} ms | {:8.2f} MB copied", "a loop over Transform",
                 times[times.size() / 2], static_cast<double>(saver.copiedBytes()) / 1e6);
    static_cast<void>(saver.snapshot(world));
    std::println("Full, for comparison          snapshot copies {:.2f} MB",
                 static_cast<double>(saver.copiedBytes()) / 1e6);

    // What tracking costs the code that writes.
    World plain;
    fill(plain, count);
    const auto loopOver = [](World &over) {
      return medianMillis(15,
                          [&] { over.each<Transform>([](Transform &transform) { transform.position[1] += 1.0f; }); });
    };
    std::println("loop over Transform: {:.3f} ms tracked, {:.3f} ms not", loopOver(world), loopOver(plain));
    const auto getAll = [&](World &over) {
      std::vector<Entity> own;
      over.each<Transform>([&](Entity entity, const Transform &) { own.push_back(entity); });
      std::ranges::shuffle(own, generator);
      return medianMillis(15, [&] {
        for (const Entity entity: own) {
          over.get<Transform>(entity).position[1] += 1.0f;
        }
      });
    };
    std::println("get of Transform in random order: {:.3f} ms tracked, {:.3f} ms not", getAll(world), getAll(plain));
  }

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): a tool run by hand, whatever it throws ends it
int main(int argc, char **argv) {
  sc::threading::init();
  const size_t millions = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1;
  World world;
  fill(world, millions * 1'000'000);

  SaveSchema all;
  all.bytes<Transform>("perf/transform", 1);
  all.bytes<Velocity>("perf/velocity", 1);
  all.bytes<Health>("perf/health", 1);
  all.bytes<Target>("perf/target", 1);
  all.bytes<Npc>("perf/npc", 1);

  const size_t raw = (world.alive() * (sizeof(Transform) + sizeof(Velocity) + sizeof(Health))) +
                     (world.alive() / 2 * sizeof(Target)) + (world.alive() / 4 * sizeof(Npc));
  std::println("{} entities, {:.1f} MB of components", world.alive(), static_cast<double>(raw) / 1e6);
  measure("everything, zstd", world, all, sc::io::defaultCodec());
  if (const sc::io::Codec *const lz4 = sc::io::lz4Codec()) {
    measure("everything, lz4", world, all, *lz4);
  }
  measure("everything, none", world, all, sc::io::noneCodec());

  measureChanged(millions * 1'000'000);

  if (argc > 2) {
    const std::filesystem::path path = std::filesystem::path{argv[2]} / "perf_save.sav";
    WorldSaver saver{all, sc::io::defaultCodec()};
    const auto onDisk = [&](const char *title, auto &&save) {
      const double millis = medianMillis(5, save);
      std::println("{:<28} {:8.2f} ms to the disk | {:8.2f} MB", title, millis,
                   static_cast<double>(std::filesystem::file_size(path)) / 1e6);
    };
    onDisk("write on one thread", [&] {
      static_cast<void>(saver.snapshot(world));
      if (!saver.writeFile(path).has_value()) {
        std::abort();
      }
    });
    onDisk("write on the lane", [&] {
      static_cast<void>(saver.snapshot(world));
      auto task = saver.write(path);
      if (!task.get().has_value()) {
        std::abort();
      }
    });
    onDisk("saveNow, all threads", [&] {
      if (!saver.saveNow(world, path).has_value()) {
        std::abort();
      }
    });
    std::filesystem::remove(path);
  }

  SaveSchema customOne;
  customOne.custom<Transform>(
      "perf/transform", 1, [](const Transform &transform, sc::ecs::SaveWriter &writer) { writer.put(transform); },
      [](sc::ecs::SaveReader &reader) { return reader.get<Transform>(); });
  customOne.bytes<Velocity>("perf/velocity", 1);
  customOne.bytes<Health>("perf/health", 1);
  customOne.bytes<Target>("perf/target", 1);
  customOne.bytes<Npc>("perf/npc", 1);
  measure("Transform custom, zstd", world, customOne, sc::io::defaultCodec());

  SaveSchema tested;
  tested.bytes<Transform>("perf/transform", 1);
  tested.bytes<Velocity>("perf/velocity", 1);
  tested.bytes<Health>("perf/health", 1).skipIf([](Entity, const Health &health) {
    return health.value == health.max;
  });
  tested.bytes<Target>("perf/target", 1);
  tested.bytes<Npc>("perf/npc", 1);
  measure("skipIf on Health, zstd", world, tested, sc::io::defaultCodec());

  SaveSchema withNpc;
  withNpc.bytes<Transform>("perf/transform", 1);
  withNpc.bytes<Velocity>("perf/velocity", 1);
  withNpc.bytes<Health>("perf/health", 1);
  withNpc.bytes<Target>("perf/target", 1);
  withNpc.bytes<Npc>("perf/npc", 1);
  withNpc.skipEntitiesIf<Npc>([](Entity, const Npc &npc) { return npc.important == 0; });
  measure("skipEntitiesIf<Npc>, zstd", world, withNpc, sc::io::defaultCodec());

  SaveSchema living;
  living.bytes<Transform>("perf/transform", 1);
  living.bytes<Velocity>("perf/velocity", 1);
  living.bytes<Health>("perf/health", 1);
  living.bytes<Target>("perf/target", 1);
  living.bytes<Npc>("perf/npc", 1);
  living.skipEntitiesIf([](Entity entity) { return (sc::ecs::indexOf(entity) & 1u) != 0; });
  measure("skipEntitiesIf(fn), zstd", world, living, sc::io::defaultCodec());
}
