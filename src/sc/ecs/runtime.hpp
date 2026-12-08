#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sc/memory/virtual_memory.hpp"

#include "world.hpp"

// Components that are not types, for what only knows them when it runs, as a mod or a
// script: named, with a size and, if they need them, functions that make, copy, move
// and end a value.
//
//   const RuntimeComponent health = registerComponent(world, {.name = "mod/health", .size = 4});
//   const float full = 100.0f;
//   emplace(world, health, entity, &full);
//   *static_cast<float *>(tryGet(world, health, entity)) -= 10.0f;
//
//   const std::array both{health, armor};
//   each(world, both, [](Entity entity, std::span<void *const> values) { ... });
//
// They live in the columns all components live in, so pages, masks and what destroy
// does are the same, in one column each with the size it was told: a value of 33 bytes
// takes 33, and its functions are kept once, by the column. Up to 1 MiB, aligned up to
// a page of the OS.
//
// Not yet: systems of the scheduler, hooks, change tracking, a loop that excludes.
// A WorldSaver throws std::logic_error at such a component with entities, as at any
// the schema does not name.
namespace sc::ecs {

  // What a component is. Without functions a value is bytes: copied as such, zero if
  // nothing is given. A size of 0 is a tag, which has no value and no functions.
  struct RuntimeComponentDesc {
    // Says which one it is: registered again, it is the same one.
    std::string name;
    size_t size = 0;
    // A power of two.
    size_t align = alignof(std::max_align_t);
    // All in a memory that has no value yet, but for destroy and from. Without
    // construct, a value is zero bytes.
    void (*construct)(void *to) = nullptr;
    void (*destroy)(void *value) noexcept = nullptr;
    // Without it a value cannot be made from another: std::logic_error when that is
    // asked for.
    void (*copy)(void *to, const void *from) = nullptr;
    // Without it copy moves as well, and a copy that throws there ends the program.
    void (*move)(void *to, void *from) noexcept = nullptr;
  };

  class RuntimeComponent;

  namespace internal {

    // A tag: only the bits.
    struct RuntimeTag {};

    struct RuntimeEntry {
      RuntimeComponentDesc desc;
      // One of them.
      Column<RuntimeValue> *values;
      Column<RuntimeTag> *tags;
      size_t stride;

      [[nodiscard]] ColumnBase &column() const noexcept {
        return values != nullptr ? static_cast<ColumnBase &>(*values) : static_cast<ColumnBase &>(*tags);
      }
      [[nodiscard]] bool contains(uint32_t index) const noexcept {
        return values != nullptr ? values->contains(index) : tags->contains(index);
      }
      struct PageView {
        const std::atomic<uint64_t> *mask;
        uint64_t summary;
        std::byte *values;
      };
      [[nodiscard]] PageView page(uint32_t number) const noexcept {
        if (values != nullptr) {
          const auto found = values->page(number);
          return {.mask = found.mask, .summary = found.summary, .values = reinterpret_cast<std::byte *>(found.values)};
        }
        const auto found = tags->page(number);
        return {.mask = found.mask, .summary = found.summary, .values = nullptr};
      }
    };

    // The ones of a world. A global of it, which goes after its columns.
    struct RuntimeRegistry : NotSavedGlobal {
      // Keeps every entry where it is: a RuntimeComponent points at it.
      std::deque<RuntimeEntry> entries;
      std::unordered_map<std::string, const RuntimeEntry *> byName;
    };

    [[nodiscard]] inline bool sameDesc(const RuntimeComponentDesc &one, const RuntimeComponentDesc &other) noexcept {
      return one.size == other.size && one.align == other.align && one.construct == other.construct &&
             one.destroy == other.destroy && one.copy == other.copy && one.move == other.move;
    }

    struct RuntimeAccess;

  } // namespace internal

  // Says which component is meant in a call, for the world it was registered in, as
  // long as that exists. Small, to keep and pass by value, and without a lookup.
  class RuntimeComponent {
  public:
    RuntimeComponent() = default;

    [[nodiscard]] explicit operator bool() const noexcept { return m_entry != nullptr; }
    [[nodiscard]] const RuntimeComponentDesc &desc() const noexcept { return m_entry->desc; }

  private:
    friend struct internal::RuntimeAccess;
    explicit RuntimeComponent(const internal::RuntimeEntry *entry) noexcept : m_entry(entry) {}
    const internal::RuntimeEntry *m_entry = nullptr;
  };

  namespace internal {
    struct RuntimeAccess {
      [[nodiscard]] static const RuntimeEntry &entry(RuntimeComponent component) noexcept {
        assert(component.m_entry != nullptr);
        return *component.m_entry;
      }
      [[nodiscard]] static RuntimeComponent make(const RuntimeEntry *entry) noexcept { return RuntimeComponent{entry}; }
    };
  } // namespace internal

  // A description of a C++ type, with the functions it needs: for a mod that is
  // compiled, and to test with.
  template<typename T>
  [[nodiscard]] RuntimeComponentDesc runtimeDescOf(std::string name) {
    static_assert(std::is_nothrow_destructible_v<T>, "sc::ecs: a component is destroyed where nothing may be thrown");
    RuntimeComponentDesc desc{.name = std::move(name), .size = std::is_empty_v<T> ? 0 : sizeof(T), .align = alignof(T)};
    if constexpr (!std::is_empty_v<T> && !(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T> &&
                                           std::is_trivially_default_constructible_v<T>) ) {
      if constexpr (std::is_default_constructible_v<T>) {
        desc.construct = [](void *to) { ::new (to) T(); };
      }
      desc.destroy = [](void *value) noexcept { static_cast<T *>(value)->~T(); };
      if constexpr (std::is_copy_constructible_v<T>) {
        desc.copy = [](void *to, const void *from) { ::new (to) T(*static_cast<const T *>(from)); };
      }
      if constexpr (std::is_nothrow_move_constructible_v<T>) {
        desc.move = [](void *to, void *from) noexcept { ::new (to) T(std::move(*static_cast<T *>(from))); };
      }
    }
    return desc;
  }

  // The component of the name, made if the world has none. std::logic_error if it has
  // one that is described otherwise, or for what cannot be: a size beyond 1 MiB, an
  // align not a power of two or beyond a page of the OS, a tag with functions, functions
  // without a way to move. Not next to anything that uses the world's components at the
  // time. The size is rounded up to the align.
  inline RuntimeComponent registerComponent(World &world, RuntimeComponentDesc desc) {
    if (desc.name.empty() || !std::has_single_bit(desc.align) || desc.align > memory::OS_PAGE_SIZE) {
      throw std::logic_error("sc::ecs: a runtime component needs a name and an align of a power of two up to a page");
    }
    const bool hasFunctions =
        desc.construct != nullptr || desc.destroy != nullptr || desc.copy != nullptr || desc.move != nullptr;
    if (desc.size == 0 && hasFunctions) {
      throw std::logic_error("sc::ecs: a runtime component without a value has no functions: " + desc.name);
    }
    if (hasFunctions && desc.copy == nullptr && desc.move == nullptr) {
      throw std::logic_error("sc::ecs: a runtime component with functions needs copy or move: " + desc.name);
    }
    if (desc.size > internal::MAX_RUNTIME_VALUE_BYTES) {
      throw std::logic_error("sc::ecs: a runtime component is too large: " + desc.name);
    }

    auto *registry = world.tryGlobal<internal::RuntimeRegistry>();
    if (registry == nullptr) {
      registry = &world.setGlobal<internal::RuntimeRegistry>();
    }
    if (const auto found = registry->byName.find(desc.name); found != registry->byName.end()) {
      if (!internal::sameDesc(found->second->desc, desc)) {
        throw std::logic_error("sc::ecs: a runtime component registered again as something else: " + desc.name);
      }
      return internal::RuntimeAccess::make(found->second);
    }
    const size_t stride = (desc.size + desc.align - 1) & ~(desc.align - 1);
    internal::RuntimeEntry entry{.desc = std::move(desc), .values = nullptr, .tags = nullptr, .stride = stride};
    if (stride == 0) {
      entry.tags = &world.addRuntimeColumn<internal::RuntimeTag>();
    } else {
      entry.values = &world.addRuntimeColumn<internal::RuntimeValue>(
          internal::ColumnLayout<internal::RuntimeValue>{stride,
                                                         entry.desc.align,
                                                         {.construct = entry.desc.construct,
                                                          .destroy = entry.desc.destroy,
                                                          .copy = entry.desc.copy,
                                                          .move = entry.desc.move}});
    }
    const internal::RuntimeEntry &kept = registry->entries.emplace_back(std::move(entry));
    registry->byName.emplace(kept.desc.name, &kept);
    return internal::RuntimeAccess::make(&kept);
  }

  // The one of the name, empty if the world has none.
  [[nodiscard]] inline RuntimeComponent findComponent(const World &world, std::string_view name) {
    const auto *const registry = world.tryGlobal<internal::RuntimeRegistry>();
    if (registry == nullptr) {
      return {};
    }
    const auto found = registry->byName.find(std::string{name});
    return found != registry->byName.end() ? internal::RuntimeAccess::make(found->second) : RuntimeComponent{};
  }

  [[nodiscard]] inline bool contains(const World &world, RuntimeComponent component, Entity entity) {
    const internal::RuntimeEntry &entry = internal::RuntimeAccess::entry(component);
    return world.valid(entity) && entry.contains(indexOf(entity));
  }

  // The value of the entity, null if it has none or does not exist any more, and for a
  // tag, for which contains says it. Stays where it is until the component goes. A
  // value is written by one thread, or read by any number.
  [[nodiscard]] inline void *tryGet(const World &world, RuntimeComponent component, Entity entity) {
    const internal::RuntimeEntry &entry = internal::RuntimeAccess::entry(component);
    if (entry.values == nullptr || !contains(world, component, entity)) {
      return nullptr;
    }
    const uint32_t index = indexOf(entity);
    std::byte *const values = entry.page(index >> PAGE_BITS).values;
    assert(values != nullptr);
    return values + (size_t{index & (PAGE_SIZE - 1)} * entry.stride);
  }

  // Gives the entity the component: a copy of what from points at, or a new value
  // without it. The value, null if the entity does not exist any more or for a tag.
  // An entity that has it already keeps it. Threads may do this as World::emplace.
  inline void *emplace(World &world, RuntimeComponent component, Entity entity, const void *from = nullptr) {
    const internal::RuntimeEntry &entry = internal::RuntimeAccess::entry(component);
    if (!world.valid(entity)) {
      return nullptr;
    }
    if (!entry.contains(indexOf(entity))) {
      if (entry.values != nullptr) {
        entry.values->emplace(entity, from);
      } else {
        entry.tags->emplace(entity);
      }
    }
    return tryGet(world, component, entity);
  }

  // False if the entity did not have it. Threads may do this as World::erase.
  inline bool erase(const World &world, RuntimeComponent component, Entity entity) {
    const internal::RuntimeEntry &entry = internal::RuntimeAccess::entry(component);
    return world.valid(entity) && entry.column().erase(entity);
  }

  // Calls the function with every entity that has all of the components, and their
  // values in that order, null for a tag: function(Entity, std::span<void *const>). As
  // with a loop of the world, it may not add or remove them next to it. At least one.
  template<typename Function>
  void each(const World &world, std::span<const RuntimeComponent> components, Function &&function) {
    if (components.empty()) {
      throw std::logic_error("sc::ecs: a loop over no runtime component");
    }
    std::vector<const internal::RuntimeEntry *> entries(components.size());
    std::vector<internal::RuntimeEntry::PageView> pages(components.size());
    std::vector<void *> values(components.size());
    for (size_t i = 0; i < components.size(); ++i) {
      entries[i] = &internal::RuntimeAccess::entry(components[i]);
    }
    std::vector<uint32_t> numbers;
    world.pageNumbers(numbers);
    for (const uint32_t number: numbers) {
      bool all = true;
      uint64_t summary = ~uint64_t{0};
      for (size_t i = 0; all && i < entries.size(); ++i) {
        pages[i] = entries[i]->page(number);
        all = pages[i].mask != nullptr;
        summary &= pages[i].summary;
      }
      if (!all) {
        continue;
      }
      const uint32_t *const generations = world.pageGenerations(number);
      const uint32_t first = number << PAGE_BITS;
      for (uint64_t words = summary; words != 0; words &= words - 1) {
        const auto word = static_cast<uint32_t>(std::countr_zero(words));
        uint64_t bits = ~uint64_t{0};
        for (const internal::RuntimeEntry::PageView &page: pages) {
          bits &= page.mask[word].load(std::memory_order_relaxed);
        }
        for (; bits != 0; bits &= bits - 1) {
          const uint32_t slot = (word * 64) + static_cast<uint32_t>(std::countr_zero(bits));
          for (size_t i = 0; i < entries.size(); ++i) {
            values[i] = pages[i].values != nullptr ? pages[i].values + (size_t{slot} * entries[i]->stride) : nullptr;
          }
          function(makeEntity(first + slot, generations[slot]), std::span<void *const>{values});
        }
      }
    }
  }

} // namespace sc::ecs
