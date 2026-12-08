#pragma once

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "relation.hpp"
#include "save.hpp"
#include "scheduler.hpp"
#include "world.hpp"

// A copy of a group of entities that name each other, as a tank and its turret: an
// Entity in a component that names one of the group names the copy of that one in the
// copy, one that names anything else stays.
//
//   const Entity tank = world.create();
//   const Entity turret = world.create();
//   world.emplace<Mesh>(tank, hull);
//   world.emplace<Mesh>(turret, barrel);
//   world.emplace<Aim>(tank, turret);
//   world.emplace<Parent>(turret, tank);
//
//   const std::array group{tank, turret};
//   std::array<Entity, 2> made;
//   instantiate<Mesh, Aim, Parent>(world, group, made);   // made[0] aims at made[1]
//
// The components are named, as a component is a type here: what is not named is not
// copied, as a tag that marks the prefabs, and a copy that is to inherit gets its
// InheritsFrom afterwards. Each is copied as itself, with its copy constructor.
//
// Where the handles are is what reflect sees: members of aggregates, also in
// aggregates, arrays and vectors in them, and of a class that names its members with
// ReflectedMembers. Other classes are passed over, with the warning of reflect unless
// reflectOnlySize says that this is meant, so an Entity in an std::optional or a map
// stays as it is. A const Entity does not compile.
//
// Related<Kind> does not compile either: the hooks of relate make it from the
// Relation<Kind> of the copies, in the order of the group.
namespace sc::ecs {

  namespace internal {

    template<typename T>
    struct IsRelated : std::false_type {};
    template<typename Kind>
    struct IsRelated<Related<Kind>> : std::true_type {};

    template<typename T>
    struct IsStdArray : std::false_type {};
    template<typename T, size_t N>
    struct IsStdArray<std::array<T, N>> : std::true_type {};

    template<typename T>
    struct IsVector : std::false_type {};
    template<typename T, typename Allocator>
    struct IsVector<std::vector<T, Allocator>> : std::true_type {};

// See memberNames in save.hpp.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wc++26-extensions"

    // Calls the function with every Entity in the object.
    template<typename T, typename Function>
    void forEachEntityIn(T &object, Function &function) {
      using Plain = std::remove_cv_t<T>;
      if constexpr (std::is_same_v<Plain, Entity>) {
        static_assert(!std::is_const_v<T>, "sc::ecs: instantiate cannot change a const Entity");
        function(object);
      } else if constexpr (std::is_array_v<Plain> || IsStdArray<Plain>::value) {
        for (auto &element: object) {
          forEachEntityIn(element, function);
        }
      } else if constexpr (std::is_same_v<Plain, std::string> || std::is_same_v<Plain, std::vector<bool>>) {
        // No Entity in these, and a vector<bool> has no elements to refer to.
      } else if constexpr (IsVector<Plain>::value) {
        for (auto &element: object) {
          forEachEntityIn(element, function);
        }
      } else if constexpr (HasReflectedMembers<Plain>) {
        std::apply([&](const auto... members) { (forEachEntityIn(object.*members, function), ...); },
                   ReflectedMembers<Plain>::MEMBERS);
      } else if constexpr (isReflectable<Plain>) {
        auto &[... each] = object;
        // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage): it does not see through a pack of bindings
        (forEachEntityIn(each, function), ...);
      } else {
        warnIfOnlySize<Plain>();
      }
    }

#pragma GCC diagnostic pop

    // From each prefab that has it, a copy of the component with handles into the
    // group changed, to the function with the entity made for that prefab.
    template<typename Component, typename From, typename Give>
    void copyToGroup(const From &from, std::span<const Entity> prefabs, std::span<const Entity> made,
                     const std::vector<std::pair<Entity, Entity>> &madeOf, Give &give) {
      static_assert(!IsRelated<Component>::value,
                    "sc::ecs: name Relation in instantiate: the hooks of relate make Related from it");
      for (size_t i = 0; i < prefabs.size(); ++i) {
        if constexpr (std::is_empty_v<Component>) {
          if (from.template contains<Component>(prefabs[i])) {
            give(made[i], Component{});
          }
        } else if (const auto *const value = from.template tryGet<const Component>(prefabs[i]); value != nullptr) {
          Component copy(*value);
          const auto changeHandle = [&](Entity &handle) {
            const auto found = std::ranges::lower_bound(madeOf, handle, {}, &std::pair<Entity, Entity>::first);
            if (found != madeOf.end() && found->first == handle) {
              handle = found->second;
            }
          };
          forEachEntityIn(copy, changeHandle);
          give(made[i], std::move(copy));
        }
      }
    }

    // Which entity was made for which prefab, by prefab.
    [[nodiscard]] inline std::vector<std::pair<Entity, Entity>> madeOfPrefabs(std::span<const Entity> prefabs,
                                                                              std::span<const Entity> made) {
      std::vector<std::pair<Entity, Entity>> madeOf(prefabs.size());
      for (size_t i = 0; i < prefabs.size(); ++i) {
        madeOf[i] = {prefabs[i], made[i]};
      }
      std::ranges::sort(madeOf);
      assert(std::ranges::adjacent_find(madeOf, {}, &std::pair<Entity, Entity>::first) == madeOf.end() &&
             "sc::ecs: an entity twice in a group");
      return madeOf;
    }

  } // namespace internal

  // Makes an entity for each of the prefabs, into made at the same place, with those
  // of the components named that the prefab has. Their onAdd hooks run as with
  // emplace, once all entities exist and in the order named, so that a handle in a
  // component is valid when a hook reads it, though what it names may lack its
  // components yet. A prefab that does not exist gets an entity without components.
  // If a copy or a hook throws, the entities made go again.
  //
  // made must be as long as prefabs, and an entity must not be twice in prefabs.
  // Nothing may run next to it, as the entities may have to go again; in a system,
  // parallel or not, the other one below is the way.
  template<typename... Components>
  void instantiate(World &world, std::span<const Entity> prefabs, std::span<Entity> made) {
    assert(prefabs.size() == made.size());
    world.create(made);
    try {
      const std::vector<std::pair<Entity, Entity>> madeOf = internal::madeOfPrefabs(prefabs, made);
      const auto give = [&]<typename T>(Entity entity, T &&value) {
        if constexpr (std::is_empty_v<std::remove_cvref_t<T>>) {
          world.template emplace<std::remove_cvref_t<T>>(entity);
        } else {
          world.template emplace<std::remove_cvref_t<T>>(entity, std::forward<T>(value));
        }
      };
      (internal::copyToGroup<Components>(std::as_const(world), prefabs, made, madeOf, give), ...);
    } catch (...) {
      world.destroy(std::span<const Entity>{made});
      throw;
    }
  }

  // The same for a system: From is a query that takes these components as const, or the
  // world where nothing runs next to it, and the entities exist right away, with their
  // components there once the stage is over. Nothing goes again if something throws:
  // what was recorded happens. Threads of a parallel loop may do this next to each
  // other, each with its own made.
  template<typename... Components, typename From>
  void instantiate(const From &from, const Commands &commands, std::span<const Entity> prefabs,
                   std::span<Entity> made) {
    assert(prefabs.size() == made.size());
    for (Entity &entity: made) {
      entity = commands.create();
    }
    const std::vector<std::pair<Entity, Entity>> madeOf = internal::madeOfPrefabs(prefabs, made);
    const auto give = [&]<typename T>(Entity entity, T &&value) {
      if constexpr (std::is_empty_v<std::remove_cvref_t<T>>) {
        commands.template emplace<std::remove_cvref_t<T>>(entity);
      } else {
        commands.template emplace<std::remove_cvref_t<T>>(entity, std::forward<T>(value));
      }
    };
    (internal::copyToGroup<Components>(from, prefabs, made, madeOf, give), ...);
  }

} // namespace sc::ecs
