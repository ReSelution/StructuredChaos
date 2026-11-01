#pragma once

#include <cassert>
#include <cstdint>

#include "world.hpp"

// Values many entities share, as those of the kind of thing they are: an entity
// that lacks a component takes it from its prefab, an ordinary entity of the same
// world that it names with InheritsFrom. A prefab may have one of its own.
//
//   const Entity goblin = world.create();
//   world.emplace<Stats>(goblin, 50.0f);
//
//   world.emplace<InheritsFrom>(entity, goblin);
//   inheritedOf<Stats>(world, entity);           // those of goblin
//   world.emplaceOrReplace<Stats>(entity, 80.0f);   // this one is different
//   world.erase<Stats>(entity);                  // and back to those of goblin
//
// Systems take it as Inherited<const Stats>. get and each do not look further than
// the entity: only who asks for this pays for it, see Inherited for what. For what
// is read and not written every frame.
//
// A prefab is an entity like any other, so a loop over Stats finds it, as well as
// entities with a value of their own, but not those that inherit it: one that is to
// pass over prefabs excludes a tag of them.
namespace sc::ecs {

  struct InheritsFrom {
    Entity prefab;
  };

  namespace internal {

    // Prefabs of prefabs, as far as anybody goes; a cycle ends here.
    inline constexpr uint32_t MAX_INHERIT_DEPTH = 16;

  } // namespace internal

  // The value of the entity, or else of its prefab, its prefab's prefab and so on;
  // null if none has one, or the way ends at a prefab that was destroyed. Threads
  // may do this next to each other as far as World::get allows.
  template<typename T>
  [[nodiscard]] const T *inheritedOf(const World &world, Entity entity) {
    for (uint32_t depth = 0; depth < internal::MAX_INHERIT_DEPTH; ++depth) {
      if (const T *const value = world.template tryGet<const T>(entity)) {
        return value;
      }
      const InheritsFrom *const link = world.template tryGet<const InheritsFrom>(entity);
      if (link == nullptr) {
        return nullptr;
      }
      entity = link->prefab;
    }
    assert(false && "sc::ecs: prefabs that inherit from each other");
    return nullptr;
  }

} // namespace sc::ecs
