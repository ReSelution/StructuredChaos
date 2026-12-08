#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "sc/threading/threading.hpp"
#include "sc/util/macros.hpp"

#include "column.hpp"
#include "entity.hpp"

namespace sc::ecs {

  // Names components the entities of a loop must not have:
  // world.each<Position, Exclude<Frozen>>(...).
  template<typename... Components>
  struct Exclude {};

  // Names a component whose changes since the loop last ran pick its
  // entities, a word of 64 at a time, see World::trackChanges:
  // Query<GpuTransform, const Transform, Changed<Transform>>. The entities
  // must have it; the function does not get it.
  template<typename Component>
  struct Changed {};

} // namespace sc::ecs

namespace sc::ecs::internal {

#ifndef NDEBUG
  // Set while a thread runs the function of World::modify.
  inline thread_local bool inModify = false;
#endif

  // Has inModify set for as long as it exists, after asserting it was not:
  // a function of modify that calls modify for another entity holds one bit
  // and waits for the next, and a thread that does the same the other way
  // round waits for it. Nothing in release builds.
  class Modifying {
  public:
#ifndef NDEBUG
    Modifying() noexcept {
      assert(!inModify && "sc::ecs: modify within modify, which can wait for a thread that waits for this one");
      inModify = true;
    }
    ~Modifying() { inModify = false; }
#else
    Modifying() noexcept = default;
#endif
    Modifying(const Modifying &) = delete;
    Modifying &operator=(const Modifying &) = delete;
  };

  // Counts a parallel loop or stage on a world for as long as it exists,
  // unless told not to, so that destroy can assert that nothing runs next to
  // it. Nothing in release builds.
  class ParallelRun {
  public:
#ifndef NDEBUG
    ParallelRun(std::atomic<uint32_t> &runs, bool counted) noexcept : m_runs(counted ? &runs : nullptr) {
      if (m_runs != nullptr) {
        m_runs->fetch_add(1, std::memory_order_relaxed);
      }
    }
    ~ParallelRun() {
      if (m_runs != nullptr) {
        m_runs->fetch_sub(1, std::memory_order_relaxed);
      }
    }
#else
    ParallelRun() noexcept = default;
#endif
    ParallelRun(const ParallelRun &) = delete;
    ParallelRun &operator=(const ParallelRun &) = delete;

#ifndef NDEBUG
  private:
    std::atomic<uint32_t> *m_runs;
#endif
  };

  // Has the columns of a loop in loopWatch for as long as it exists, see
  // assertNotLooped. Nothing in release builds.
  template<size_t Count>
  class LoopWatcher {
  public:
#ifndef NDEBUG
    explicit LoopWatcher(const std::array<const std::atomic<ColumnBase *> *, Count> &columns) noexcept :
        m_columns(columns), m_watch{.columns = m_columns, .index = ~uint32_t{0}, .outer = loopWatch} {
      loopWatch = &m_watch;
    }
    ~LoopWatcher() { loopWatch = m_watch.outer; }

    // The loop calls its function for the entity at the index now.
    void at(uint32_t index) noexcept { m_watch.index = index; }
#else
    explicit LoopWatcher(const std::array<const std::atomic<ColumnBase *> *, Count> &) noexcept {}

    void at(uint32_t) noexcept {}
#endif
    LoopWatcher(const LoopWatcher &) = delete;
    LoopWatcher &operator=(const LoopWatcher &) = delete;

#ifndef NDEBUG
  private:
    std::array<const std::atomic<ColumnBase *> *, Count> m_columns;
    LoopWatch m_watch;
#endif
  };

  // Sorts items by the page of their entity, keeping their order, so that
  // every page can go to one thread: no other thread touches it in any
  // column then, and what happens to one entity keeps its order. For
  // World::destroy and CommandApplier.
  //
  // A counting sort over the pages that have items: count gives each of them
  // a number of its own and counts the items of every segment per number, a
  // thread per segment, noting the number of every item; place puts the
  // items in order by those numbers, again a thread per segment, each in the
  // places the segments before it leave.
  // Sorting 1M changes on one thread took about 2.8 ms, as long as applying
  // them. Counted per page number instead, every segment had a count for
  // every page there may be, 4 MiB each with 2^20 pages, and finding the
  // pages went through all of them: add + remove through Commands took 19
  // instead of 0.54 ms.
  template<typename Item>
  class PageSort {
  public:
    // The items are counted and placed in pieces of this many, so that one
    // long span of them does not leave the work to one thread.
    static constexpr size_t SEGMENT = size_t{1} << 16;

    PageSort() = default;
    ~PageSort() {
      if (m_numbers != nullptr) {
        memory::release(m_numbers, NUMBERS_BYTES);
      }
    }
    PageSort(const PageSort &) = delete;
    PageSort &operator=(const PageSort &) = delete;

    void clear() noexcept {
      m_segments.clear();
      m_starts.clear();
      m_total = 0;
    }

    // More items, after those added before.
    void add(std::span<Item> items) {
      for (size_t first = 0; first < items.size(); first += SEGMENT) {
        m_segments.push_back(items.subspan(first, std::min(SEGMENT, items.size() - first)));
        m_starts.push_back(m_total);
        m_total += m_segments.back().size();
      }
    }

    // indexOf gives the index of an item; one past INDEX_LIMIT (the null
    // entity) has no page and goes to none instead, on the thread that
    // counts it. The pages come out by number.
    template<typename IndexOf, typename None>
    void count(size_t helpers, const IndexOf &indexOf, const None &none) {
      if (m_numbers == nullptr) {
        m_numbers = static_cast<std::atomic<uint32_t> *>(memory::reserve(NUMBERS_BYTES));
        memory::commit(m_numbers, NUMBERS_BYTES);
      }
      if (m_counts.size() < m_segments.size()) {
        m_counts.resize(m_segments.size());
        m_numbered.resize(m_segments.size());
      }
      m_noted = m_total <= NOTED_ITEMS;
      if (m_noted && m_itemNumbers.size() < m_total) {
        m_itemNumbers.resize(m_total);
      }
      m_used.store(0, std::memory_order_relaxed);
      threading::parallelFor(m_segments.size(), 1, helpers, [&](size_t first, size_t last) {
        for (size_t segment = first; segment < last; ++segment) {
          if (m_noted) {
            countSegment<true>(segment, indexOf, none);
          } else {
            countSegment<false>(segment, indexOf, none);
          }
        }
      });
      // The pages by number straight from m_numbers, from the lowest to the
      // highest, where they lie close enough together; otherwise sorted. On
      // one thread while the others wait: sorting them took 126 instead of
      // 6 µs for 1M items in 3 907 pages (of 16M entities), 2.6 ms instead
      // of 64 µs in 61 000 pages (of 256M), where all of count and place
      // took 6.0 instead of 3.5 ms.
      size_t found = 0;
      uint32_t lowest = NO_PAGE;
      uint32_t highest = 0;
      for (size_t segment = 0; segment < m_segments.size(); ++segment) {
        found += m_numbered[segment].size();
        for (const Found &each: m_numbered[segment]) {
          lowest = std::min(lowest, each.page);
          highest = std::max(highest, each.page);
        }
      }
      m_found.clear();
      if (found != 0 && size_t{highest - lowest} < SCAN_SPREAD * found) {
        for (uint32_t page = lowest; page <= highest; ++page) {
          const uint32_t number = m_numbers[page].load(std::memory_order_relaxed);
          if (number != 0) {
            m_found.push_back({.page = page, .number = number - 1});
          }
        }
      } else {
        for (size_t segment = 0; segment < m_segments.size(); ++segment) {
          m_found.insert(m_found.end(), m_numbered[segment].begin(), m_numbered[segment].end());
        }
        std::ranges::sort(m_found, {}, &Found::page);
      }
      m_pages.resize(m_found.size());
      for (size_t i = 0; i < m_found.size(); ++i) {
        m_pages[i] = m_found[i].page;
      }
    }

    // After count, for the items of the pages; leaves the numbers of the
    // pages unused. Without it, uncount does that. indexOf as for count.
    template<typename IndexOf>
    void place(size_t helpers, const IndexOf &indexOf) {
      // Where every page and the items of every segment in it start, going
      // through the counts a segment at a time: through the pages, and the
      // counts of every segment for each, this took 216 instead of 16 µs for
      // 1M items in 3 907 pages (of 16M entities), 3.4 ms instead of 0.26 ms
      // in 61 000 pages, on one thread while the others wait.
      // The items of every number first; a number taken by a thread that
      // lost the race for its page has none.
      m_numberItems.assign(m_used.load(std::memory_order_relaxed), 0);
      for (size_t segment = 0; segment < m_segments.size(); ++segment) {
        const std::vector<uint32_t> &counts = m_counts[segment];
        for (size_t number = 0; number < counts.size(); ++number) {
          m_numberItems[number] += counts[number];
        }
      }
      // From here on where the next item of the number goes.
      m_offsets.resize(m_found.size() + 1);
      uint32_t at = 0;
      for (size_t i = 0; i < m_found.size(); ++i) {
        m_offsets[i] = at;
        uint32_t &items = m_numberItems[m_found[i].number];
        const uint32_t here = items;
        items = at;
        at += here;
      }
      m_offsets.back() = at;
      // From here on where the next item of the segment in the page goes.
      for (size_t segment = 0; segment < m_segments.size(); ++segment) {
        std::vector<uint32_t> &counts = m_counts[segment];
        for (size_t number = 0; number < counts.size(); ++number) {
          const uint32_t here = counts[number];
          counts[number] = m_numberItems[number];
          m_numberItems[number] += here;
        }
      }
      m_order.resize(at);
      threading::parallelFor(m_segments.size(), 1, helpers, [&](size_t first, size_t last) {
        for (size_t segment = first; segment < last; ++segment) {
          uint32_t *const places = m_counts[segment].data();
          if (m_noted) {
            const uint32_t *const numbers = m_itemNumbers.data() + m_starts[segment];
            Item *const items = m_segments[segment].data();
            for (size_t k = 0; k < m_segments[segment].size(); ++k) {
              if (numbers[k] != NO_PAGE) {
                m_order[places[numbers[k]]++] = items + k;
              }
            }
          } else {
            Last last;
            for (Item &item: m_segments[segment]) {
              const uint32_t index = indexOf(item);
              if (index < INDEX_LIMIT) {
                m_order[places[numberOf(index >> PAGE_BITS, last, nullptr)]++] = &item;
              }
            }
          }
        }
      });
      uncount();
    }

    // Leaves the numbers of the pages unused for the next sort.
    void uncount() noexcept {
      for (const uint32_t page: m_pages) {
        m_numbers[page].store(0, std::memory_order_relaxed);
      }
    }

    // The pages that have items, by number, as count found them.
    [[nodiscard]] std::span<const uint32_t> pages() const noexcept { return m_pages; }

    // After place: where the items of pages()[i] start among all, and the
    // items themselves.
    [[nodiscard]] uint32_t offset(size_t i) const noexcept { return m_offsets[i]; }
    [[nodiscard]] std::span<Item *const> page(size_t i) const noexcept {
      return std::span<Item *const>{m_order}.subspan(m_offsets[i], m_offsets[i + 1] - m_offsets[i]);
    }

  private:
    // For every page there may be, all zero from the OS and with memory only
    // where pages are used.
    static constexpr size_t NUMBERS_BYTES = (size_t{1} << (INDEX_BITS - PAGE_BITS)) * sizeof(std::atomic<uint32_t>);
    // No page, for Last before the first item and for an item in none.
    static constexpr uint32_t NO_PAGE = ~uint32_t{0};
    // count goes through m_numbers for the pages up to this many slots per
    // page found, 32 bytes. Chosen, not measured at the border: 200 pages
    // spread over all 2^20 are sorted, as fast as before.
    static constexpr size_t SCAN_SPREAD = 8;
    // count notes the number of every item up to this many items, for place
    // to take instead of reading the items again: destroying 100K entities
    // through Commands on all threads took 292 instead of 316 µs. For 1M
    // items the 4 MB of numbers cost more than they saved, presumably as
    // they pushed the items out of the 32 MiB L3: 1M recorded changes on
    // all threads took 3.79 instead of 3.47 ms. Limits of 128K, 256K and
    // 512K measured the same for both; nothing between 100K and 1M items
    // was measured, so the lowest.
    static constexpr size_t NOTED_ITEMS = size_t{1} << 17;

    struct Found {
      uint32_t page;
      uint32_t number;
    };

    // The page and number of the item before, which the next one mostly
    // shares: looking the number up for every item, count and place took 80
    // and 74 instead of 51 and 45 µs for 100 000 items in 25 pages.
    struct Last {
      uint32_t page = NO_PAGE;
      uint32_t number = 0;
    };

    // Counts the items of the segment per number, and notes the number of
    // every item with NOTE.
    template<bool NOTE, typename IndexOf, typename None>
    void countSegment(size_t segment, const IndexOf &indexOf, const None &none) {
      std::vector<uint32_t> &counts = m_counts[segment];
      counts.clear();
      m_numbered[segment].clear();
      uint32_t *const numbers = NOTE ? m_itemNumbers.data() + m_starts[segment] : nullptr;
      Last last;
      size_t k = 0;
      for (Item &item: m_segments[segment]) {
        const uint32_t index = indexOf(item);
        if (index >= INDEX_LIMIT) {
          none(item);
          if constexpr (NOTE) {
            numbers[k++] = NO_PAGE;
          }
          continue;
        }
        const uint32_t taken = numberOf(index >> PAGE_BITS, last, &m_numbered[segment]);
        if constexpr (NOTE) {
          numbers[k++] = taken;
        }
        if (taken >= counts.size()) [[unlikely]] {
          counts.resize(taken + 1, 0);
        }
        ++counts[taken];
      }
    }

    // The number of the page, given to it if it has none; a page that gets
    // one here goes to numbered. Of threads that race for a page, the ones
    // that lose leave the number they took unused.
    uint32_t numberOf(uint32_t page, Last &last, std::vector<Found> *numbered) {
      if (page == last.page) [[likely]] {
        return last.number;
      }
      std::atomic<uint32_t> &slot = m_numbers[page];
      uint32_t found = slot.load(std::memory_order_relaxed);
      if (found == 0) {
        const uint32_t taken = m_used.fetch_add(1, std::memory_order_relaxed);
        if (slot.compare_exchange_strong(found, taken + 1, std::memory_order_relaxed)) {
          found = taken + 1;
          numbered->push_back({.page = page, .number = taken});
        }
      }
      last = {.page = page, .number = found - 1};
      return last.number;
    }

    std::vector<std::span<Item>> m_segments;
    // Where the items of every segment start among all, and their number.
    std::vector<size_t> m_starts;
    size_t m_total = 0;
    // The number of every item, NO_PAGE for one without a page, if noted.
    std::vector<uint32_t> m_itemNumbers;
    bool m_noted = false;
    // The number of every page plus one while sorting, zero in between.
    std::atomic<uint32_t> *m_numbers = nullptr;
    std::atomic<uint32_t> m_used{0};
    // Per segment the pages it gave a number, with it. A list of the page of
    // every number, as long as there are items, was 400 KiB to fill with
    // zeros for 100 000 items in a sort that had not sorted as many before:
    // World::parallelDestroy in a new world took 300 instead of 240 µs.
    std::vector<std::vector<Found>> m_numbered;
    // Per segment and number, while sorting; as long as the highest number
    // the segment has an item of.
    std::vector<std::vector<uint32_t>> m_counts;
    std::vector<Found> m_found;
    std::vector<uint32_t> m_pages;
    std::vector<uint32_t> m_offsets;
    std::vector<Item *> m_order;
    // Per number, while place works out where the items go.
    std::vector<uint32_t> m_numberItems;
  };

  // Far more than a program has: a world only reserves the addresses for
  // them, see World::m_table.
  inline constexpr size_t MAX_COMPONENT_TYPES = size_t{1} << 16;
  // The first so many have their place in the world itself, which is found
  // a little faster.
  inline constexpr size_t NEAR_COMPONENT_TYPES = 256;

  inline std::atomic<size_t> nextComponentIndex{0};

  // The first use of componentIndex for a type. Out of line and cold: with
  // this inside it, componentIndex was not inlined, and every get called it
  // (three gets per entity took 38 % longer, the unpack benchmarks of
  // ecs_benchmark with gcc).
  [[gnu::noinline, gnu::cold]] inline size_t makeComponentIndex() {
    const size_t next = nextComponentIndex.fetch_add(1, std::memory_order_relaxed);
    if (next >= MAX_COMPONENT_TYPES) [[unlikely]] {
      throw std::length_error("sc::ecs: more component types than MAX_COMPONENT_TYPES");
    }
    return next;
  }

  inline constexpr size_t NO_COMPONENT_INDEX = ~size_t{0};

  // The index of the type once it has one. Initialized as a constant, so
  // that componentIndex looks at no guard: as a static of componentIndex,
  // every get, emplace and erase checked the guard of its initialization,
  // and the call that initializes it was in every loop of them. Getting a
  // component of 100K entities in random order took 364 instead of 284 µs
  // with GCC, 431 instead of 378 µs with Clang; adding and removing a
  // component on 100K entities through Commands took Clang 45.7 instead of
  // 37.4M instructions, 2.33 instead of 1.74 ms (GCC 1.66 to 1.70 ms either
  // way).
  template<typename Component>
  inline std::atomic<size_t> componentIndexOf{NO_COMPONENT_INDEX};

  // componentIndex the first time for the type, out of the way of the
  // loops it is in. Of threads that race for it, those that lose leave the
  // index they took unused.
  template<typename Component>
  SC_NOINLINE SC_COLD size_t assignComponentIndex() {
    const size_t taken = makeComponentIndex();
    size_t expected = NO_COMPONENT_INDEX;
    if (componentIndexOf<Component>.compare_exchange_strong(expected, taken, std::memory_order_relaxed)) {
      return taken;
    }
    return expected;
  }

  // A number for every component type of the program, the same in all worlds:
  // where a world keeps the column of the type, found without a search, and
  // what the scheduler tells the components of two systems apart by. Throws
  // std::length_error for a type beyond MAX_COMPONENT_TYPES, the first time
  // it is used and every time after. Inlined: GCC kept part of it a call
  // otherwise, and the gets above took 299 instead of 288 µs.
  template<typename Component>
  SC_FORCE_INLINE size_t componentIndex() {
    const size_t index = componentIndexOf<Component>.load(std::memory_order_relaxed);
    if (index != NO_COMPONENT_INDEX) [[likely]] {
      return index;
    }
    return assignComponentIndex<Component>();
  }

  inline std::atomic<size_t> nextGlobalIndex{0};
  inline std::atomic<uint64_t> nextWorldId{1};

  // Base of a global value that only marks how a world was set up, which whoever
  // loads a save does again: a save does not ask about it.
  struct NotSavedGlobal {};

  // A number for every type of global value (World::setGlobal), the same in
  // all worlds and apart from the component types: where a world keeps the
  // value, and what the scheduler tells the globals of two systems apart by.
  template<typename T>
  size_t globalIndex() {
    static const size_t index = nextGlobalIndex.fetch_add(1, std::memory_order_relaxed);
    return index;
  }

  // A hook of a component as the scheduler sees it: what it uses, a
  // SystemAccess, opaque to the world, which does not know the type.
  struct HookAccess {
    size_t component;
    std::shared_ptr<const void> access;
  };

  // Far more sets of components than a program creates entities with, see
  // setIndex.
  inline constexpr size_t MAX_COMPONENT_SETS = size_t{1} << 16;

  // The sets of components setIndex has numbered, each as its sorted
  // component indices, at its number.
  inline std::mutex componentSetMutex;
  inline std::vector<std::vector<size_t>> componentSets;

  // The first use of setIndex for a list of components: the number of the
  // set, the one it already has if another list of the same components in
  // another order came first. Out of line and cold, as makeComponentIndex.
  [[gnu::noinline, gnu::cold]] inline size_t makeSetIndex(std::vector<size_t> components) {
    std::ranges::sort(components);
    const auto [last, end] = std::ranges::unique(components);
    components.erase(last, end);
    const std::scoped_lock lock{componentSetMutex};
    const auto found = std::ranges::find(componentSets, components);
    if (found != componentSets.end()) {
      return static_cast<size_t>(found - componentSets.begin());
    }
    if (componentSets.size() >= MAX_COMPONENT_SETS) {
      throw std::length_error("sc::ecs: more sets of components to create entities with than MAX_COMPONENT_SETS");
    }
    componentSets.push_back(std::move(components));
    return componentSets.size() - 1;
  }

  // A number for every set of components the program creates entities with,
  // the same in all worlds and whatever the order of the types: where a
  // world keeps the area of the set, found without a search.
  //
  // A static with its guard, unlike componentIndex: create of components
  // looks at the guard for every entity, but kept as componentIndexOf,
  // creating 100K entities with 2 components and destroying them took 6
  // (GCC) and 2 (Clang) fewer instructions per entity and no less time:
  // 1837 µs with GCC and 1847 µs with Clang, against 1836 and 1843 µs with
  // the guard (perf_ecs_world create).
  template<typename... Components>
  size_t setIndex() {
    static const size_t index = makeSetIndex({componentIndex<Components>()...});
    return index;
  }

  // Reserved addresses that get their memory from the start on, as far as
  // they are used: the bytes before the count may be touched, the ones
  // behind it not yet (on Windows they fault, elsewhere commit does
  // nothing). memory::commit may run for the same bytes on several threads,
  // so growing takes no lock.
  class CommittedStart {
  public:
    explicit CommittedStart(size_t bytes) noexcept : m_bytes(bytes) {}

    // Makes the bytes before end usable; end is at most the size given.
    SC_FORCE_INLINE void reach(std::byte *start, size_t end) {
      if (end > m_committed.load(std::memory_order_acquire)) [[unlikely]] {
        grow(start, end);
      }
    }

  private:
    // Whole pages of the OS, but not past the end of the part.
    [[gnu::noinline, gnu::cold]] void grow(std::byte *start, size_t end) {
      const size_t target =
          std::min(m_bytes, (end + memory::OS_PAGE_SIZE - 1) / memory::OS_PAGE_SIZE * memory::OS_PAGE_SIZE);
      size_t committed = m_committed.load(std::memory_order_acquire);
      if (committed < target) {
        memory::commit(start + committed, target - committed);
      }
      while (committed < target && !m_committed.compare_exchange_weak(committed, target, std::memory_order_acq_rel,
                                                                      std::memory_order_acquire)) {
      }
    }

    std::atomic<size_t> m_committed{0};
    size_t m_bytes;
  };

  template<typename... Types>
  struct List {};

  // Sorts the parameters of a loop into the components to get and the
  // excluded ones.
  template<typename Get, typename Excluded, typename... Terms>
  struct Split;

  template<typename... Get, typename... Excluded>
  struct Split<List<Get...>, List<Excluded...>> {
    using GetList = List<Get...>;
    using ExcludedList = List<Excluded...>;
  };

  template<typename... Get, typename... Excluded, typename Term, typename... Rest>
  struct Split<List<Get...>, List<Excluded...>, Term, Rest...> : Split<List<Get..., Term>, List<Excluded...>, Rest...> {
  };

  template<typename... Get, typename... Excluded, typename... More, typename... Rest>
  struct Split<List<Get...>, List<Excluded...>, Exclude<More...>, Rest...>
      : Split<List<Get...>, List<Excluded..., More...>, Rest...> {};

  // Changed is neither, see ChangedIn.
  template<typename... Get, typename... Excluded, typename Component, typename... Rest>
  struct Split<List<Get...>, List<Excluded...>, Changed<Component>, Rest...>
      : Split<List<Get...>, List<Excluded...>, Rest...> {};

  // The components of the Changed terms.
  template<typename Found, typename... Terms>
  struct ChangedIn {
    using Type = Found;
  };
  template<typename... Found, typename Component, typename... Rest>
  struct ChangedIn<List<Found...>, Changed<Component>, Rest...> : ChangedIn<List<Found..., Component>, Rest...> {};
  template<typename... Found, typename Term, typename... Rest>
  struct ChangedIn<List<Found...>, Term, Rest...> : ChangedIn<List<Found...>, Rest...> {};

  template<typename... Terms>
  using ChangedList = ChangedIn<List<>, Terms...>::Type;

  // The component at a slot of a page's values, nothing for a component
  // without members.
  template<typename Values>
  auto componentOn(Values values, uint32_t slot) {
    if constexpr (std::is_null_pointer_v<Values>) {
      return std::tuple<>{};
    } else {
      return std::forward_as_tuple(values[slot]);
    }
  }

  // Whether a function takes the entity before the components of a tuple.
  template<typename Function, typename Components>
  inline constexpr bool takesEntity = false;
  template<typename Function, typename... Components>
  inline constexpr bool takesEntity<Function, std::tuple<Components...>> =
      std::is_invocable_v<Function &, Entity, Components...>;

} // namespace sc::ecs::internal

namespace sc::ecs {

  // Entities and their components.
  //
  // A component is stored at the index of its entity, so all components of an
  // entity are at the same place of their columns and a loop over several
  // components needs neither a lookup nor components kept in a common order.
  //
  // create and valid are safe from the threads of the pool at any time. A
  // component type is either read by any number of threads or written by one.
  // Adding and removing components is also safe for several threads as long as
  // every thread keeps to other entities, which is what the functions of
  // parallelEach do with their own entity and the ones they create. For an
  // entity that several threads may go for there is tryEmplace, and erase:
  // one of them does it; emplaceOrReplace makes them wait for each other. The value of a component is another matter:
  // it is written by one thread, or read by any number. destroy must have nothing running next to it.
  //
  // A const world is only read: valid, contains, get and loops over const
  // components. None of them makes the column of a component the world never
  // had.
  class World {
  public:
    template<typename Component>
    using ColumnOf = internal::Column<std::remove_const_t<Component>>;

    // The pages are those of every column of the world, see Pages.
    explicit World(Pages pages = Pages::Auto) : m_pages(pages), m_table(memory::reserve(TABLE_BYTES)) {
      // All null from the start, and without memory until used, see
      // CommittedStart.
      auto *const start = static_cast<std::byte *>(m_table);
      m_farColumns = {reinterpret_cast<std::atomic<internal::ColumnBase *> *>(start), FAR_COMPONENT_TYPES};
      m_columnList = {reinterpret_cast<internal::ColumnBase **>(start + FAR_BYTES), 2 * internal::MAX_COMPONENT_TYPES};
      m_setAreas = {reinterpret_cast<std::atomic<uint32_t> *>(start + FAR_BYTES + LIST_BYTES),
                    internal::MAX_COMPONENT_SETS};
    }

    ~World() {
      const size_t count = m_columnCount.load(std::memory_order_relaxed);
      for (size_t i = 0; i < count; ++i) {
        delete m_columnList[i];
      }
      memory::release(m_table, TABLE_BYTES);
      if (m_killPlace != nullptr) {
        memory::release(m_killPlace, KILL_PLACE_BYTES);
      }
    }

    World(const World &) = delete;
    World &operator=(const World &) = delete;

    // What the columns of this world are backed with.
    [[nodiscard]] Pages pages() const noexcept { return m_pages; }

    // An entity without components, in the area of those.
    //
    // Inlined, as EntityAllocator::create: since the chunks of the free list
    // Clang kept one of the two out of line, and creating 100K entities one
    // by one with 2 components took 155 instead of 141 instructions per
    // entity.
    [[nodiscard]] SC_FORCE_INLINE Entity create() {
      const CreateWatch watch{*this};
      return m_entities.create();
    }

    // An entity in the area of a set of components, without them: entities
    // created for the same components, in whatever order, lie together in the
    // same pages, and a column has pages only where its components are. The
    // components are added afterwards, with emplace; what is added later
    // than planned or not at all does not move the entity.
    //
    //   const Entity player = world.create<Position, Velocity, Health>();
    //   world.emplace<Position>(player, 0.0f, 0.0f);
    template<typename... Components>
      requires(sizeof...(Components) != 0)
    [[nodiscard]] Entity create() {
      const CreateWatch watch{*this};
      return m_entities.create(areaOf<Components...>());
    }

    // The same for every place of the span.
    template<typename... Components>
      requires(sizeof...(Components) != 0)
    void create(std::span<Entity> entities) {
      const CreateWatch watch{*this};
      m_entities.create(entities, areaOf<Components...>(), [](uint32_t, uint32_t) {});
    }

    // An entity with the components, in the area of its set of components:
    // entities created with the same components, in whatever order, lie
    // together in the same pages, and a column has pages only where its
    // components are. What is added later does not move the entity.
    //
    //   const Entity player = world.create(Position{}, Velocity{}, Health{100});
    //
    // If making a component throws, the entity stays with those before it.
    //
    // Inlined: Clang called it, and Column::emplace and
    // EntityAllocator::create from it, for every entity; creating 100K
    // entities with 2 components and destroying them took 40.0 instead of
    // 32.4M instructions (30.7M with destroy inlined as well), GCC inlined
    // both: 30.9M either way.
    template<typename First, typename... Rest>
    // Not for a span of entities, see the next one, which a std::vector
    // only turns into when it is not const.
      requires(!std::is_convertible_v<First &, std::span<Entity>> && !std::is_same_v<First, Rare>)
    [[nodiscard]] SC_FORCE_INLINE Entity create(const First &first, const Rest &...rest) {
      const CreateWatch watch{*this};
      const Entity entity = m_entities.create(areaOf<First, Rest...>());
      column<First>().emplace(entity, first);
      (column<Rest>().emplace(entity, rest), ...);
      return entity;
    }

    // An entity for every place of the span, each with a copy of every given
    // component, in the area of the set as create of one:
    //
    //   std::vector<Entity> bullets(1000);
    //   world.create(bullets, Position{}, Velocity{1.0f, 0.0f});
    //
    // The same as create and emplace for each of them, only faster: the
    // columns are told how many components are coming and take them a page at
    // a time. As safe from several threads as those two are. If a copy
    // throws, every entity of the span is made all the same, those from the
    // page it threw in on with some or none of the components, and the
    // exception is thrown on.
    template<typename... Components>
    void create(std::span<Entity> entities, const Components &...components) {
      const CreateWatch watch{*this};
      (column<Components>().expect(entities.size()), ...);
      const auto fill = [&]([[maybe_unused]] uint32_t first, [[maybe_unused]] uint32_t count) {
        (column<Components>().fill(first, count, components), ...);
      };
      if constexpr (sizeof...(Components) == 0) {
        m_entities.create(entities, fill);
      } else {
        try {
          m_entities.create(entities, areaOf<Components...>(), fill);
        } catch (...) {
          (addedAll<Components>(entities), ...);
          throw;
        }
        (addedAll<Components>(entities), ...);
      }
    }

    // An entity for every place of the span, in the area of the set, each
    // with the components make gives for its place, as a std::tuple of them:
    //
    //   world.create<Position, Velocity>(bullets, [&](size_t i) {
    //     return std::tuple{Position{x[i], y[i]}, Velocity{speed, 0.0f}};
    //   });
    //
    // The values are moved into place a page at a time, as create of copies
    // does. If make throws, every entity of the span is made all the same,
    // those from the page it threw in on without components, and the
    // exception is thrown on.
    template<typename... Components, typename Make>
      requires(sizeof...(Components) != 0 && std::is_invocable_v<Make &, size_t>)
    void create(std::span<Entity> entities, Make &&make) {
      static_assert((std::is_nothrow_move_constructible_v<Components> && ...),
                    "the components are moved into place, where nothing may be thrown");
      const CreateWatch watch{*this};
      (column<Components>().expect(entities.size()), ...);
      size_t done = 0;
      try {
        m_entities.create(entities, areaOf<Components...>(), [&](uint32_t first, uint32_t count) {
          while (count != 0) {
            const uint32_t here = std::min(count, PAGE_SIZE - (first & (PAGE_SIZE - 1)));
            makeRun<Components...>(first, here, done, make);
            first += here;
            count -= here;
            done += here;
          }
        });
      } catch (...) {
        (addedAll<Components>(entities), ...);
        throw;
      }
      (addedAll<Components>(entities), ...);
    }

    // An entity that is unlike most others, see Rare. It is an entity like any
    // other, only with an index from an area of its own.
    [[nodiscard]] Entity create(Rare) {
      const CreateWatch watch{*this};
      return m_entities.create(rare);
    }

    [[nodiscard]] bool valid(Entity entity) const noexcept { return m_entities.valid(entity); }

    // How many entities exist. Nothing may create or destroy entities next
    // to it, see EntityAllocator::alive.
    [[nodiscard]] size_t alive() const noexcept { return m_entities.alive(); }

    // Removes the entity with all of its components. False if it does not
    // exist (any more). Nothing may run next to it, as next to
    // CommandList::apply, which calls it for Commands::destroy: it takes the
    // components away without locked instructions (Column::eraseAlone), and
    // gives the index back to a list that create takes from without a lock.
    // From a system, Commands::destroy records it for later. The onRemove
    // hooks of its components run first, while it has all of them. Inlined
    // as create of components, see there.
    SC_FORCE_INLINE bool destroy(Entity entity) {
      assertAlone();
      const internal::EntityAllocator::Living living = m_entities.find(entity);
      if (!living) {
        return false;
      }
      if (!m_removeHooked.empty()) [[unlikely]] {
        runRemoveHooks(entity);
      }
      const DestroyWatch watch{*this};
      // From ASK_COLUMNS_FROM on, only the columns that have it get the
      // virtual call, see ColumnPages.
      const uint32_t index = indexOf(entity);
      const size_t count = m_columnCount.load(std::memory_order_relaxed);
      if (count < ASK_COLUMNS_FROM) {
        for (size_t i = 0; i < count; ++i) {
          m_columnList[i]->eraseAlone(index);
        }
      } else {
        eraseAsking(index, count);
      }
      m_entities.destroy(living, index);
      return true;
    }

    // destroy for many entities at once; one given twice or no longer there
    // is left out. Returns how many were destroyed. Nothing may run next to
    // it, as next to destroy. First a bit for every entity in a kill mask of
    // its page, then per column one call that takes them away a word at a
    // time (up to 64 entities with one change of the mask) and changes the
    // count once per page, instead of everything per entity and column. The
    // onRemove hooks of all of them run first.
    size_t destroy(std::span<const Entity> entities) {
      assertAlone();
      if (!m_removeHooked.empty()) [[unlikely]] {
        // Once per entity, also for one given twice.
        std::vector<Entity> each(entities.begin(), entities.end());
        std::ranges::sort(each);
        const auto [last, end] = std::ranges::unique(each);
        each.erase(last, end);
        for (const Entity entity: each) {
          if (valid(entity)) {
            runRemoveHooks(entity);
          }
        }
      }
      return destroyQuietly(entities);
    }

    // The onRemove hooks of the components of the entity, on the calling
    // thread, each under its making bit, while the entity has them all, for
    // what destroys it without them (parallelDestroy).
    void runRemoveHooks(Entity entity) noexcept {
      for (internal::ColumnBase *const column: m_removeHooked) {
        column->runRemoved(entity);
      }
    }

    [[nodiscard]] bool hasRemoveHooks() const noexcept { return !m_removeHooked.empty(); }

    // Every column of the world, in the order they were made. For what goes
    // through all of them with nothing running next to it, as a save.
    [[nodiscard]] std::span<internal::ColumnBase *const> columns() const noexcept {
      return m_columnList.first(m_columnCount.load(std::memory_order_acquire));
    }

    // The numbers of the pages the world has, in the order they were made. Nothing
    // may create next to it.
    void pageNumbers(std::vector<uint32_t> &numbers) const {
      numbers.resize(m_entities.pageCount());
      for (uint32_t place = 0; place < numbers.size(); ++place) {
        numbers[place] = m_entities.pageAt(place);
      }
    }

    // See EntityAllocator::mirrorPages and mirrorGeneration, and Extractor.
    [[nodiscard]] bool mirrorPages(const World &from) { return m_entities.mirrorPages(from.m_entities); }
    void mirrorGeneration(const World &from, uint32_t place) noexcept {
      m_entities.mirrorGeneration(from.m_entities, place);
    }
    void warmMirror(uint32_t number) { m_entities.warmMirror(number); }

    // The generations of a page of the world, by slot.
    [[nodiscard]] const uint32_t *pageGenerations(uint32_t number) const noexcept {
      return m_entities.generation(number << PAGE_BITS);
    }

    // What the entities of the world are, see EntityAllocator::save.
    void saveEntities(internal::AllocatorState &state) const { m_entities.save(state); }

    // Takes on such a state in a world that has made no entity. False for one
    // that does not hold together, see EntityAllocator::restore. A set of
    // components gets a new area for its next entity, past those of the state,
    // unless restoreSetArea gives it its old one.
    [[nodiscard]] bool restoreEntities(const internal::AllocatorState &state) {
      if (!m_entities.restore(state)) {
        return false;
      }
      for (const internal::AllocatorState::Area &area: state.areas) {
        m_nextArea = std::max(m_nextArea, area.number + 1);
      }
      return true;
    }

    // The area of the set at its internal::setIndex, 0 if it has made no entity
    // here. Nothing may create next to it.
    [[nodiscard]] uint32_t setArea(size_t set) {
      m_setsCommitted.reach(reinterpret_cast<std::byte *>(m_setAreas.data()),
                            (set + 1) * sizeof(std::atomic<uint32_t>));
      return m_setAreas[set].load(std::memory_order_relaxed);
    }

    // The set goes on in an area of the state of restoreEntities: its next
    // entities take up the free indices there and lie next to the old ones.
    void restoreSetArea(size_t set, uint32_t area) {
      m_setsCommitted.reach(reinterpret_cast<std::byte *>(m_setAreas.data()),
                            (set + 1) * sizeof(std::atomic<uint32_t>));
      m_setAreas[set].store(area, std::memory_order_relaxed);
    }

    // Keeps track of when the component of an entity was last added or may
    // have been changed, for Changed<Component> in loops and queries: a tick
    // of the clock of the world for every 64 entities of a page, so a change
    // marks its neighbours of the word as well. Written by every loop that
    // takes the component to write, for every word it goes through, and by
    // get and tryGet of a non-const one, modify, emplaceOrModify,
    // emplaceOrReplace and every add, also through Edit and Commands. A
    // column that does not track costs nothing but a look whether it does.
    // Not while the column is used: components there before count as
    // unchanged.
    template<typename Component>
    World &trackChanges() {
      column<Component>().trackChanges(m_clock);
      return *this;
    }

    // The clock of trackChanges. Writes take the tick it shows; the
    // scheduler moves it on before every system and every apply, so a
    // system that remembers it after its run sees what came after. Starts at
    // 1, after the tick of components that never changed.
    [[nodiscard]] uint32_t tick() const noexcept { return m_clock.load(std::memory_order_relaxed); }
    uint32_t advanceTick(uint32_t by = 1) noexcept { return m_clock.fetch_add(by, std::memory_order_relaxed) + by; }

    // Tells this world from every other of the program, also from one that
    // lived at the same address before.
    [[nodiscard]] uint64_t id() const noexcept { return m_id; }

    // For the scheduler: counts a stage that runs its systems on the pool for
    // as long as the result exists, if parallel, see assertAlone. Nothing in
    // release builds.
    // NOLINTNEXTLINE(readability-convert-member-functions-to-static): uses members in debug builds
    [[nodiscard]] internal::ParallelRun parallelRun([[maybe_unused]] bool parallel) const noexcept {
#ifndef NDEBUG
      return {m_parallelRuns, parallel};
#else
      return {};
#endif
    }

  private:
    // Counts a create or a destroy for as long as it exists and asserts that
    // none of the other kind runs: create takes indices from the free lists
    // without a lock and adds components, destroy gives indices back and
    // takes components away without locked instructions. For a thread of
    // the user's own, which assertAlone does not see; caught only where the
    // two meet in time. Each side counts itself before it looks at the
    // other (seq_cst both), so of two that meet, at least one sees the
    // other. A destroy counts only once its onRemove hooks are done, which
    // may create on its thread. Nothing in release builds.
    template<bool CREATE>
    class Watch {
    public:
#ifndef NDEBUG
      explicit Watch(const World &world) noexcept : m_own(CREATE ? &world.m_creates : &world.m_destroys) {
        m_own->fetch_add(1, std::memory_order_seq_cst);
        if constexpr (CREATE) {
          assert(world.m_destroys.load(std::memory_order_seq_cst) == 0 &&
                 "sc::ecs: create next to a destroy on another thread; nothing may run next to destroy");
        } else {
          assert(world.m_creates.load(std::memory_order_seq_cst) == 0 &&
                 "sc::ecs: destroy next to a create on another thread; nothing may run next to destroy");
        }
      }
      ~Watch() { m_own->fetch_sub(1, std::memory_order_seq_cst); }
#else
      explicit Watch(const World & /*world*/) noexcept {}
#endif
      Watch(const Watch &) = delete;
      Watch &operator=(const Watch &) = delete;

#ifndef NDEBUG
    private:
      std::atomic<uint32_t> *m_own;
#endif
    };
    using CreateWatch = Watch<true>;
    using DestroyWatch = Watch<false>;

    // destroy gives indices back to lists that create takes from without a
    // lock, and takes components away without locked instructions. A loop or
    // stage on other threads is all the world can tell about here; a thread
    // of the user's own that creates next to it is caught by Watch.
    // NOLINTNEXTLINE(readability-convert-member-functions-to-static): uses members in debug builds
    void assertAlone() const noexcept {
      assert(m_parallelRuns.load(std::memory_order_relaxed) == 0 &&
             "sc::ecs: destroy next to a parallel loop or stage; record it with Commands::destroy");
    }

    size_t destroyQuietly(std::span<const Entity> entities) {
      assertAlone();
      const DestroyWatch watch{*this};
      if (m_killPlace == nullptr) {
        // Without memory until a block is used, see startKillBlock.
        m_killPlace = static_cast<uint32_t *>(memory::reserve(KILL_PLACE_BYTES));
      }
      // The bits of the entities of one word of a kill page, gathered here
      // while the entities come in its order and written once it changes:
      // the entities next to each other wrote the same word and touched,
      // each waiting for the write before. Creating 100K entities with 2
      // components at once and destroying them at once took 1.64 instead of
      // 1.92M cycles with GCC, 1.74 instead of 2.19M with Clang; the same
      // entities in random order took 431 instead of 433 µs to destroy with
      // GCC, but 512 instead of 474 µs with Clang (551 with [[likely]] on
      // the same word, GCC then 446).
      uint32_t word = NO_WORD;
      uint32_t place = 0;
      uint64_t bits = 0;
      const size_t destroyed = m_entities.destroyMany(entities, [&](uint32_t index) {
        const uint64_t bit = uint64_t{1} << (index % 64);
        if (index / 64 == word) {
          bits |= bit;
          return;
        }
        if (bits != 0) {
          addKills(m_killPages[place - 1], word, bits);
        }
        const uint32_t number = index >> PAGE_BITS;
        const uint32_t block = number / KILL_BLOCK_PAGES;
        if ((m_killBlocks[block / 64] & (uint64_t{1} << (block % 64))) == 0) [[unlikely]] {
          startKillBlock(block);
        }
        // The place of the page in m_killPages, plus one; zero for none yet.
        place = m_killPlace[number];
        if (place == 0) [[unlikely]] {
          place = addKillPage(number);
        }
        word = index / 64;
        bits = bit;
      });
      if (bits != 0) {
        addKills(m_killPages[place - 1], word, bits);
      }
      const size_t count = m_columnCount.load(std::memory_order_relaxed);
      const std::span<const internal::KillPage> pages{m_killPages};
      const bool ask = count >= ASK_COLUMNS_FROM;
      for (size_t i = 0; i < count; ++i) {
        if (!ask || m_columnPages[i].mayHave(pages)) {
          m_columnList[i]->eraseAlone(pages);
        }
      }
      for (const internal::KillPage &kill: m_killPages) {
        m_killPlace[kill.number] = 0;
      }
      m_killPages.clear();
      return destroyed;
    }

    // Gives a block of m_killPlace its memory, all zero; all of it would be
    // 4 MiB against the commit limit on Windows. In blocks, not from the
    // start on as CommittedStart: the areas of sets start far apart, the
    // second one in the middle of the pages.
    SC_NOINLINE SC_COLD void startKillBlock(uint32_t block) {
      memory::commit(m_killPlace + (size_t{block} * KILL_BLOCK_PAGES), memory::OS_PAGE_SIZE);
      m_killBlocks[block / 64] |= uint64_t{1} << (block % 64);
    }

    // A page for destroyQuietly to gather entities in, at the end of
    // m_killPages: its place there, plus one. Not inlined: in the function
    // for every entity, the KillPage made for push_back took GCC a stack
    // frame of 632 bytes, and the function saved 4 (GCC) or 6 (Clang)
    // registers on every call, also where the page was there; neither
    // compiler inlined it. Creating 100K entities with 2 components at once and
    // destroying them at once took 2.06 instead of 2.48M cycles with GCC,
    // 2.77 instead of 3.51M with Clang.
    SC_NOINLINE uint32_t addKillPage(uint32_t number) {
      m_killPages.push_back({.number = number});
      const auto place = static_cast<uint32_t>(m_killPages.size());
      m_killPlace[number] = place;
      return place;
    }

    // The entities of the word (index / 64) of the page that destroyQuietly
    // gathered, given as their bits. Not a lambda with the word and the bits
    // taken by reference: Clang did not inline that one, which kept them in
    // memory.
    static SC_FORCE_INLINE void addKills(internal::KillPage &kill, uint32_t word, uint64_t bits) noexcept {
      constexpr uint32_t WORDS = PAGE_SIZE / 64;
      kill.words[word % WORDS] |= bits;
      kill.touched |= uint64_t{1} << (word % WORDS);
    }

  public:
    // The same on the calling thread and on every pool thread that has
    // nothing else to do, for many entities: sorted by page with PageSort,
    // and every page on one thread, which ends its entities and takes their
    // components away in every column. Giving the indices back to the free
    // lists is spread as well (EntityAllocator::giveMany of pages).
    // Ending the entities was most of it on one thread: 6.6 ns per entity
    // without components, and 0.4 to 0.6 ns more per column. Fewer than
    // ENTITIES_PER_THREAD, or all in one page, are done as destroy does.
    // Without the onRemove hooks, which CommandApplier runs before on all
    // threads (runRemoveHooks).
    size_t parallelDestroy(std::span<const Entity> entities) {
      assertAlone();
      const DestroyWatch watch{*this};
      const size_t helpers = entities.size() / ENTITIES_PER_THREAD;
      if (helpers == 0) {
        return destroyQuietly(entities);
      }
      m_destroySort.clear();
      m_destroySort.add(entities);
      const auto index = [](const Entity &entity) { return indexOf(entity); };
      m_destroySort.count(helpers, index, [](const Entity &) {});
      if (m_destroySort.pages().size() <= 1) {
        m_destroySort.uncount();
        return destroyQuietly(entities);
      }
      m_destroySort.place(helpers, index);
      const std::span<const uint32_t> pages = m_destroySort.pages();
      m_freed.resize(entities.size());
      m_freedCounts.resize(pages.size());
      const size_t columns = m_columnCount.load(std::memory_order_relaxed);
      threading::parallelFor(pages.size(), 1, helpers, [&](size_t first, size_t last) {
        internal::KillPage kill;
        for (size_t i = first; i < last; ++i) {
          kill = {.number = pages[i]};
          // Where the indices of this page go, in the order of the pages.
          uint32_t *const freed = m_freed.data() + m_destroySort.offset(i);
          uint32_t count = 0;
          for (const Entity *const entity: m_destroySort.page(i)) {
            if (m_entities.kill(*entity)) {
              const uint32_t slot = indexOf(*entity) & (PAGE_SIZE - 1);
              kill.words[slot / 64] |= uint64_t{1} << (slot % 64);
              kill.touched |= uint64_t{1} << (slot / 64);
              freed[count++] = indexOf(*entity);
            }
          }
          m_freedCounts[i] = count;
          if (count != 0) {
            const std::span<const internal::KillPage> page{&kill, 1};
            for (size_t c = 0; c < columns; ++c) {
              if (columns < ASK_COLUMNS_FROM || m_columnPages[c].mayHave(page)) {
                m_columnList[c]->eraseAlone(page);
              }
            }
          }
        }
      });
      size_t destroyed = 0;
      m_freedPages.resize(pages.size());
      for (size_t i = 0; i < pages.size(); ++i) {
        m_freedPages[i] = {m_freed.data() + m_destroySort.offset(i), m_freedCounts[i]};
        destroyed += m_freedCounts[i];
      }
      m_entities.giveMany(std::span<const std::span<const uint32_t>>{m_freedPages}, helpers);
      return destroyed;
    }

    // Removes the components and leaves the entity, as destroy does, but
    // safe next to threads that keep to other entities.
    void eraseAll(Entity entity) noexcept {
      assert(valid(entity));
      const size_t count = m_columnCount.load(std::memory_order_acquire);
      for (size_t i = 0; i < count; ++i) {
        m_columnList[i]->erase(entity);
      }
    }

    // The second half: the entity must exist and have no components.
    void release(Entity entity) {
      assert(valid(entity));
      m_entities.destroy(entity);
    }

    // The entity must exist and not have the component yet. An entity that
    // was destroyed has its index no longer: the component would be that of
    // whichever entity gets the index next. Always Emplaced::Made, see
    // Emplaced for why there is no reference to the component.
    //
    // Inlined, as erase: Clang inlines a type's emplace on its own only
    // where it is called from one place in the translation unit (cost about
    // -14 000 then, 560 against a threshold of 250 from three), so the
    // components used most stayed calls. Adding a component to 100K entities
    // and removing it took 13.1 instead of 11.0M instructions, 822 instead
    // of 777 µs; GCC inlined it: 779 µs either way.
    template<typename Component, typename... Args>
    SC_FORCE_INLINE Emplaced emplace(Entity entity, Args &&...args) {
      assert(valid(entity));
      return column<Component>().emplace(entity, std::forward<Args>(args)...);
    }

    // Gives the entity the component, or a new one made from the arguments
    // in place of the one it has; that one stays if making it throws.
    // Emplaced::Made or Emplaced::Replaced. One step with the component
    // locked, see Column::emplaceOrReplace for which other threads may go for
    // it at the same time.
    template<typename Component, typename... Args>
    Emplaced emplaceOrReplace(Entity entity, Args &&...args) {
      assert(valid(entity));
      return column<Component>().emplaceOrReplace(entity, std::forward<Args>(args)...);
    }

    // Calls the function with the component of the entity, as modify does,
    // or gives the entity one made from the arguments if it has none:
    // Emplaced::Made or Emplaced::Modified. One step with the component
    // locked: of threads that do this for the same entity at the same time,
    // one makes it and the others change it.
    //
    //   world.emplaceOrModify<Damage>(target, [&](Damage &damage) { damage.value += hit; }, hit);
    //
    // The function must not call modify, which is asserted.
    template<typename Component, typename Function, typename... Args>
    Emplaced emplaceOrModify(Entity entity, Function &&function, Args &&...args) {
      static_assert(!std::is_const_v<Component>, "emplaceOrModify is for writing");
      assert(valid(entity));
      [[maybe_unused]] const internal::Modifying modifying;
      return column<Component>().emplaceOrModify(entity, std::forward<Function>(function), std::forward<Args>(args)...);
    }

    // Gives the entity the component unless it has it: Emplaced::Made, or
    // Emplaced::There if it had it or another thread was first. Several
    // threads may do this for the same entity at the same time, also next to
    // threads that erase it: the component is made once, by the first of
    // them, and the entity has it only when it is made in full.
    template<typename Component, typename... Args>
    Emplaced tryEmplace(Entity entity, Args &&...args) {
      assert(valid(entity));
      return column<Component>().tryEmplace(entity, std::forward<Args>(args)...);
    }

    // Calls the function with the component of the entity, locked against
    // other threads that modify it at the same time: of two threads that deal
    // damage to the same target, the second sees the health the first left.
    // False, without a call, if the entity does not have the component.
    //
    //   world.modify<Health>(target, [](Health &health) { health.value -= 10; });
    //
    // Within a parallel loop the way to change a component of another
    // entity, which get does not allow there. Only safe while nothing reads
    // or writes the component without modify at the same time: not the
    // function of a loop that takes it. The function must not call modify
    // itself, which is asserted. See Column::modify.
    template<typename Component, typename Function>
    bool modify(Entity entity, Function &&function) {
      static_assert(!std::is_const_v<Component>, "modify is for writing; a const component is read with get");
      assert(valid(entity));
      [[maybe_unused]] const internal::Modifying modifying;
      return column<Component>().modify(indexOf(entity), std::forward<Function>(function));
    }

    // The entity must exist. False if it did not have the component, or if
    // another thread removed it at the same time. Inlined, see emplace.
    template<typename Component>
    SC_FORCE_INLINE bool erase(Entity entity) {
      assert(valid(entity));
      return column<Component>().erase(entity);
    }

    // Any entity may be asked for: one that does not exist (any more) has no
    // components, whatever the entity has that got its index.
    template<typename Component>
    [[nodiscard]] bool contains(Entity entity) const {
      const ColumnOf<Component> *const found = findColumn<Component>();
      // In this order: mostly the answer is no, without a look at the entity.
      return found != nullptr && found->contains(indexOf(entity)) && valid(entity);
    }

    // The entity must exist and have the component. In the function of a
    // parallel loop, writing a component of another entity through it is the
    // caller's to keep apart from the other threads of the loop, which may be
    // at the same entity; modify of Edit takes turns with them.
    template<typename Component>
    [[nodiscard]] Component &get(Entity entity) {
      static_assert(ColumnOf<Component>::HAS_VALUE,
                    "a component without members has no value to get; ask with contains");
      assert(valid(entity));
      ColumnOf<Component> &found = column<Component>();
      if constexpr (!std::is_const_v<Component>) {
        // Taken to be written, see trackChanges.
        found.touch(indexOf(entity));
      }
      return found.get(indexOf(entity));
    }

    template<typename Component>
    [[nodiscard]] const std::remove_const_t<Component> &get(Entity entity) const {
      static_assert(ColumnOf<Component>::HAS_VALUE,
                    "a component without members has no value to get; ask with contains");
      assert(valid(entity));
      const ColumnOf<Component> *const found = findColumn<Component>();
      assert(found != nullptr);
      return found->get(indexOf(entity));
    }

    // The component of the entity, or null if it does not have one, also for
    // an entity that does not exist (any more): get checked first, as EnTT's
    // try_get. As get in a parallel loop.
    template<typename Component>
    [[nodiscard]] Component *tryGet(Entity entity) {
      static_assert(ColumnOf<Component>::HAS_VALUE,
                    "a component without members has no value to get; ask with contains");
      Component *const found = foundIn(findColumn<Component>(), entity);
      if constexpr (!std::is_const_v<Component>) {
        if (found != nullptr) {
          findColumn<Component>()->touch(indexOf(entity));
        }
      }
      return found;
    }

    template<typename Component>
    [[nodiscard]] const std::remove_const_t<Component> *tryGet(Entity entity) const {
      static_assert(ColumnOf<Component>::HAS_VALUE,
                    "a component without members has no value to get; ask with contains");
      return foundIn(findColumn<Component>(), entity);
    }

    // The column of a component, which is made on first use. Inlined: GCC
    // called it from emplace and get, and getting a component of 100K
    // entities in random order took 381 instead of 362 µs (Clang inlined it:
    // 433 µs either way). Forcing get, tryGet, contains, modify and the other
    // ways to add inline as well gained nothing, also called from several
    // places, and made get with GCC and modify with Clang slower again.
    //
    // The far columns behind a branch of their own: with one expression for
    // both slots, Clang chose between them with a cmov, so the load of the
    // slot waited for the compare and for m_farColumns, in every get. A loop
    // of get in a function of its own took Clang 293 instead of 252 µs (GCC
    // 239 µs either way).
    template<typename Component>
    [[nodiscard]] SC_FORCE_INLINE ColumnOf<Component> &column() {
      using Type = std::remove_const_t<Component>;
      const size_t index = internal::componentIndex<Type>();
      if (index < internal::NEAR_COMPONENT_TYPES) [[likely]] {
        if (internal::ColumnBase *found = m_columns[index].load(std::memory_order_acquire)) [[likely]] {
          return static_cast<internal::Column<Type> &>(*found);
        }
        return makeColumn<Type>(m_columns[index]);
      }
      return farColumn<Type>(index);
    }

    // The column of a component, null as long as nothing made it: no entity
    // of the world ever had the component then.
    template<typename Component>
    [[nodiscard]] const ColumnOf<Component> *findColumn() const {
      return static_cast<const ColumnOf<Component> *>(slotOf<Component>().load(std::memory_order_acquire));
    }

    // A column of its own, which no type leads to: only what it returns does, see
    // registerComponent. Goes with the world as every column does.
    template<typename Type, typename... Layout>
    [[nodiscard]] internal::Column<Type> &addRuntimeColumn(const Layout &...layout) {
      const std::scoped_lock lock{m_columnMutex};
      const size_t count = m_columnCount.load(std::memory_order_relaxed);
      // The list has twice the room, so that the columns of types, which stop at their
      // limit in componentIndex, need not look: these stop where the first half ends.
      if (count >= internal::MAX_COMPONENT_TYPES) {
        throw std::length_error("sc::ecs: more columns than MAX_COMPONENT_TYPES");
      }
      m_listCommitted.reach(reinterpret_cast<std::byte *>(m_columnList.data()),
                            (count + 1) * sizeof(internal::ColumnBase *));
      std::unique_ptr<internal::Column<Type>> owned{new internal::Column<Type>{m_pages, layout...}};
      m_columnPages.push_back(owned->headerPages());
      auto *const made = owned.release();
      m_columnList[count] = made;
      m_columnCount.store(count + 1, std::memory_order_release);
      return *made;
    }

    // A value the world has once, not per entity, such as the time of the
    // frame or the input: made from the arguments, or assigned if the world
    // has one already, which stays where it is. Systems take it as Global<T>,
    // which tells the scheduler whether they read or write it:
    //
    //   world.setGlobal<GameTime>(0.0f);
    //   scheduler.add([](Global<GameTime> time) { time->seconds += 1.0f / 60.0f; });
    //
    // Not while systems that take globals run: the first value of a type may
    // move the others' places (a system that takes the world runs alone).
    template<typename T, typename... Args>
    T &setGlobal(Args &&...args) {
      static_assert(std::is_same_v<T, std::remove_cvref_t<T>>, "setGlobal names the type of the value");
      const size_t index = internal::globalIndex<T>();
      if (index >= m_globals.size()) {
        m_globals.resize(index + 1);
        m_globalNames.resize(index + 1);
      }
      std::shared_ptr<void> &held = m_globals[index];
      if (held != nullptr) {
        T &value = *static_cast<T *>(held.get());
        value = T{std::forward<Args>(args)...};
        return value;
      }
      held = std::make_shared<T>(std::forward<Args>(args)...);
      if constexpr (!std::is_base_of_v<internal::NotSavedGlobal, T>) {
        m_globalNames[index] = internal::typeName<T>();
      }
      return *static_cast<T *>(held.get());
    }

    // The global value of the type, std::logic_error if the world has none.
    template<typename T>
    [[nodiscard]] T &global() {
      T *const value = tryGlobal<T>();
      if (value == nullptr) {
        throw std::logic_error("sc::ecs: the world has no global value of this type");
      }
      return *value;
    }
    template<typename T>
    [[nodiscard]] const T &global() const {
      return const_cast<World *>(this)->global<T>();
    }

    // The same, or null if the world has none.
    template<typename T>
    [[nodiscard]] T *tryGlobal() noexcept {
      const size_t index = internal::globalIndex<T>();
      return index < m_globals.size() ? static_cast<T *>(m_globals[index].get()) : nullptr;
    }
    template<typename T>
    [[nodiscard]] const T *tryGlobal() const noexcept {
      return const_cast<World *>(this)->tryGlobal<T>();
    }

    // The types of global values by internal::globalIndex, for what goes
    // through all of them, as a save: empty where the world has none, or one
    // that is an internal::NotSavedGlobal.
    [[nodiscard]] std::span<const std::string_view> globalNames() const noexcept { return m_globalNames; }

    // Calls the hook with every entity that gets the component, and the
    // component, right after it got it, on the thread that gave it, and so
    // on several at once:
    //
    //   world.onAdd<Body>([](Entity entity, Body &body, Edit<Cell> cells) { ... });
    //
    // After these two, the hook takes the parameters of a system, which the
    // scheduler counts as used by every system that adds the component with
    // Edit or LocalEdit: Edit, LocalEdit, Spawn, Commands, queries, Resources,
    // Emit and Global<const T>. The value is the one the entity has, held
    // with its making bit where the way it came takes one, so the hook must
    // not go for that component of that entity with Edit or World, which
    // debug builds assert; it changes it through the reference. Components
    // added through Commands get their hooks once the changes of the stage
    // are done, those added outside a system right away, where Commands and
    // Emit are not to be had. Defined in scheduler.hpp. Not while systems
    // run.
    template<typename Component, typename F>
    World &onAdd(F &&hook);

    // The same for every entity that loses the component, or is destroyed
    // with it, while it still has it, on the thread that takes it away:
    //
    //   world.onRemove<Parent>([](Entity entity, Parent &parent, Commands commands) { ... });
    //
    // The parameters are counted as for onAdd. Where the way takes the making
    // bit, the hook runs under it, and erase takes it for a component with
    // these hooks also where it would not otherwise. The component is gone
    // from loops and contains by then, and the hook must not go for it, as
    // for onAdd. Components removed through Commands are moved out before
    // they go and get their hooks once the changes of the stage are done,
    // those of entities destroyed through Commands right before they go, on
    // all threads, after the onAdd hooks of the stage. A hook that throws
    // ends the program: the component is half gone by then, as with a
    // destructor that throws. Not when the world goes. Defined in
    // scheduler.hpp.
    template<typename Component, typename F>
    World &onRemove(F &&hook);

    // What the scheduler counts the hooks of the world as using, and a
    // number that changes with every hook.
    [[nodiscard]] std::span<const internal::HookAccess> hookAccess() const noexcept { return m_hookAccess; }
    [[nodiscard]] uint64_t hookVersion() const noexcept { return m_hookVersion; }

    // Calls the function with the components of every entity that has all of
    // them. A const component is only read; the entity comes first if the
    // function takes one:
    //
    //   world.each<Position, const Velocity>([](Position &pos, const Velocity &vel) { ... });
    //   world.each<const Health, Exclude<Frozen>>([](Entity entity, const Health &health) { ... });
    //
    // The function may add and remove any component of the entity it is
    // called with; removing one the loop goes through is fine for the loop,
    // but the reference the function got goes with it. On every other entity,
    // also one it creates, it leaves the components the loop names alone,
    // excluded ones included: no adding, removing, modify or replacing. So
    // the loop goes through exactly the entities that had the components when
    // it started. What other entities get or lose of these goes through
    // Commands. A component taken from an entity later in its word or in a
    // full page would be called destroyed, and whether the loop gets to one
    // that was given or taken one would depend on where it lies. Debug builds
    // assert, see internal::assertNotLooped. Other components of other
    // entities are free to change, see parallelEach for doing it from several
    // threads.
    //
    // A reference the function gets is meant for the call. Components do not
    // move, so it stays on the component until that is removed or its entity
    // destroyed, through Commands also at the end of the stage; nothing
    // catches one that is kept longer, whose memory may by then be another
    // entity's or given back. Kept until a later stage, it is read next to
    // the systems the scheduler lets write the component then.
    template<typename... Terms, typename Function>
    void each(Function &&function) {
      eachSince<Terms...>(0, function);
    }

    // The same for a world that is only read: every component is a const one.
    template<typename... Terms, typename Function>
    void each(Function &&function) const {
      eachSince<Terms...>(0, function);
    }

    // The same, with the Changed terms counted from a tick of the clock: the
    // words changed after it. each counts from 0, every change there was. A
    // query of a system counts from the end of its last run. Changed of a
    // component whose changes are not tracked throws std::logic_error.
    template<typename... Terms, typename Function>
    void eachSince(uint32_t since, Function &&function) {
      using Lists = internal::Split<internal::List<>, internal::List<>, Terms...>;
      using Changes = internal::ChangedList<Terms...>;
      const auto changed = findColumns(Changes{});
      if (!changedReady(changed)) {
        return;
      }
      eachInPages(typename Lists::GetList{}, typename Lists::ExcludedList{}, Changes{},
                  columnsOf(typename Lists::GetList{}), findColumns(typename Lists::ExcludedList{}), changed, since, 0,
                  m_entities.pageCount(), function);
    }

    template<typename... Terms, typename Function>
    void eachSince(uint32_t since, Function &&function) const {
      using Lists = internal::Split<internal::List<>, internal::List<>, Terms...>;
      using Changes = internal::ChangedList<Terms...>;
      assertOnlyRead(typename Lists::GetList{});
      const auto columns = findColumns(typename Lists::GetList{});
      const auto changed = findColumns(Changes{});
      if (!allFound(columns) || !changedReady(changed)) {
        // No entity ever had one of the components.
        return;
      }
      eachInPages(typename Lists::GetList{}, typename Lists::ExcludedList{}, Changes{}, columns,
                  findColumns(typename Lists::ExcludedList{}), changed, since, 0, m_entities.pageCount(), function);
    }

    // The same on the calling thread and on every pool thread that has nothing
    // else to do, with the same rule for the components the loop names. Each
    // thread gets entities of its own, so the function may add and remove
    // components here as well. To an entity that is not its own, which the
    // function of another thread may have in mind as well, it gives a
    // component the loop does not name with tryEmplace. Taking one away with
    // erase is safe as far as the world goes, but not for a thread that is
    // using the component just then: see Commands::erase of the scheduler.
    template<typename... Terms, typename Function>
    void parallelEach(Function &&function, size_t grain = 1) {
      parallelEachSince<Terms...>(0, function, grain);
    }

    // The same for a world that is only read: every component is a const one.
    template<typename... Terms, typename Function>
    void parallelEach(Function &&function, size_t grain = 1) const {
      parallelEachSince<Terms...>(0, function, grain);
    }

    // The same with the Changed terms counted from a tick, see eachSince.
    template<typename... Terms, typename Function>
    void parallelEachSince(uint32_t since, Function &&function, size_t grain = 1) {
      using Lists = internal::Split<internal::List<>, internal::List<>, Terms...>;
      using Changes = internal::ChangedList<Terms...>;
      const auto changed = findColumns(Changes{});
      if (!changedReady(changed)) {
        return;
      }
      parallelEachOf(typename Lists::GetList{}, typename Lists::ExcludedList{}, Changes{},
                     columnsOf(typename Lists::GetList{}), findColumns(typename Lists::ExcludedList{}), changed, since,
                     function, grain);
    }

    template<typename... Terms, typename Function>
    void parallelEachSince(uint32_t since, Function &&function, size_t grain = 1) const {
      using Lists = internal::Split<internal::List<>, internal::List<>, Terms...>;
      using Changes = internal::ChangedList<Terms...>;
      assertOnlyRead(typename Lists::GetList{});
      const auto columns = findColumns(typename Lists::GetList{});
      const auto changed = findColumns(Changes{});
      if (!allFound(columns) || !changedReady(changed)) {
        return;
      }
      parallelEachOf(typename Lists::GetList{}, typename Lists::ExcludedList{}, Changes{}, columns,
                     findColumns(typename Lists::ExcludedList{}), changed, since, function, grain);
    }

    // How many pages were handed out to entities, in all areas.
    [[nodiscard]] uint32_t pageCount() const noexcept { return m_entities.pageCount(); }

  private:
    // From how many columns on destroy asks a column whether it has an
    // entity before the virtual call that takes it away. Up to about 16 the
    // CPU predicts the calls, and asking only costs. One by one, ns per
    // destroy without / with asking (Ryzen 7 5800X): 16 columns 36 / 38-41,
    // 20 columns 47.6 / 46, 24 columns 82 / 56, 100 columns 900 / 225.
    static constexpr size_t ASK_COLUMNS_FROM = 20;

    // The part of destroy for many columns, out of line: inlined, it made the
    // loop for few columns slower as well (2 columns 8.4 instead of 8.0 ns,
    // out of line 8.2).
    [[gnu::noinline]] void eraseAsking(uint32_t index, size_t count) noexcept {
      for (size_t i = 0; i < count; ++i) {
        if (m_columnPages[i].hasAt(index)) {
          m_columnList[i]->eraseAlone(index);
        }
      }
    }

    // How many entities a loop needs before another thread helps with it.
    static constexpr size_t ENTITIES_PER_THREAD = 1024;

    // The values of count entities from index first on, in one page, made
    // by make for the places from place on.
    template<typename... Components, typename Make>
    void makeRun(uint32_t first, uint32_t count, size_t place, Make &make) {
      const std::tuple values{column<Components>().startRun(first, count)...};
      [&]<size_t... C>(std::index_sequence<C...>) {
        uint32_t made = 0;
        try {
          for (; made < count; ++made) {
            std::tuple<Components...> components = make(place + made);
            (construct(std::get<C>(values), made, std::get<C>(components)), ...);
          }
        } catch (...) {
          ((std::get<C>(values) != nullptr ? std::destroy_n(std::get<C>(values), made) : nullptr), ...);
          (column<Components>().abandonRun(first, count), ...);
          throw;
        }
        (column<Components>().finishRun(first, count), ...);
      }(std::index_sequence_for<Components...>{});
    }

    // Moves a component to its place among the values of a page; nothing for
    // a component without members.
    template<typename Component>
    static void construct(Component *values, uint32_t at, Component &component) noexcept {
      if constexpr (ColumnOf<Component>::HAS_VALUE) {
        ::new (static_cast<void *>(values + at)) Component(std::move(component));
      }
    }

    // The area of a set of components in this world, given the next one free
    // the first time.
    template<typename... Components>
    [[nodiscard]] uint32_t areaOf() {
      const size_t set = internal::setIndex<std::remove_cvref_t<Components>...>();
      m_setsCommitted.reach(reinterpret_cast<std::byte *>(m_setAreas.data()),
                            (set + 1) * sizeof(std::atomic<uint32_t>));
      std::atomic<uint32_t> &slot = m_setAreas[set];
      if (const uint32_t area = slot.load(std::memory_order_acquire); area != 0) [[likely]] {
        return area;
      }
      return makeArea(slot);
    }

    // The rest of areaOf, for the first entity of a set. Out of line and
    // cold, as makeColumn.
    [[gnu::noinline, gnu::cold]] uint32_t makeArea(std::atomic<uint32_t> &slot) {
      const std::scoped_lock lock{m_columnMutex};
      if (const uint32_t area = slot.load(std::memory_order_relaxed); area != 0) {
        return area;
      }
      if (m_nextArea >= internal::EntityAllocator::AREA_LIMIT) {
        throw std::length_error("sc::ecs: more sets of components in a world than EntityAllocator::AREA_LIMIT");
      }
      const uint32_t area = m_nextArea++;
      slot.store(area, std::memory_order_release);
      return area;
    }

    // The component of the entity in a column that may be null, or null; in
    // the order of contains.
    template<typename Column>
    [[nodiscard]] auto *foundIn(Column *column, Entity entity) const {
      using Value = std::remove_reference_t<decltype(column->get(0))>;
      if (column == nullptr || !column->contains(indexOf(entity)) || !valid(entity)) {
        return static_cast<Value *>(nullptr);
      }
      return &column->get(indexOf(entity));
    }

    // Where the column of a component is kept, null in it until it is made.
    //
    // The far slots behind a branch of their own, as in column: Clang chose
    // between the slots with a cmov otherwise, also with the branch but
    // without [[likely]]. For 100K entities in random order, const get took
    // Clang 244 instead of 279 µs, contains 394 instead of 431 µs and tryGet
    // 573 instead of 587 µs. GCC laid out tryGet differently with [[likely]],
    // 557 instead of 529 µs, the rest the same for it.
    template<typename Component>
    [[nodiscard]] const std::atomic<internal::ColumnBase *> &slotOf() const {
      const size_t index = internal::componentIndex<std::remove_const_t<Component>>();
      if (index < internal::NEAR_COMPONENT_TYPES) [[likely]] {
        return m_columns[index];
      }
      return farSlot(index);
    }

    // slotOf for a type from NEAR_COMPONENT_TYPES on, out of the loops that
    // look up a column.
    SC_NOINLINE SC_COLD const std::atomic<internal::ColumnBase *> &farSlot(size_t index) const {
      return farSlotAt(index);
    }

    // The far slot of a type, with its memory.
    std::atomic<internal::ColumnBase *> &farSlotAt(size_t index) const {
      const size_t at = index - internal::NEAR_COMPONENT_TYPES;
      m_farCommitted.reach(reinterpret_cast<std::byte *>(m_farColumns.data()),
                           (at + 1) * sizeof(std::atomic<internal::ColumnBase *>));
      return m_farColumns[at];
    }

    // The columns of the components a loop names, as it uses them: a loop
    // only looks into a column, what it writes are the components.
    template<typename... Components>
    using Columns = std::tuple<const ColumnOf<Components> *...>;

    template<typename... Components>
    [[nodiscard]] Columns<Components...> columnsOf(internal::List<Components...>) {
      return Columns<Components...>{&column<Components>()...};
    }

    // Null for the ones nothing made yet.
    template<typename... Components>
    [[nodiscard]] Columns<Components...> findColumns(internal::List<Components...>) const {
      return Columns<Components...>{findColumn<Components>()...};
    }

    template<typename... Each>
    [[nodiscard]] static bool allFound(const std::tuple<Each...> &columns) {
      return std::apply([](const auto *...each) { return ((each != nullptr) && ...); }, columns);
    }

    // Whether the columns of the Changed terms are there, so that an entity
    // may have the components: std::logic_error for one that does not track.
    template<typename... Each>
    [[nodiscard]] static bool changedReady(const std::tuple<Each...> &columns) {
      return std::apply(
          [](const auto *...each) {
            if (((each != nullptr && !each->tracksChanges()) || ...)) {
              throw std::logic_error("sc::ecs: Changed of a component whose changes are not tracked, see "
                                     "World::trackChanges");
            }
            return ((each != nullptr) && ...);
          },
          columns);
    }

    template<typename... Get>
    static void assertOnlyRead(internal::List<Get...>) {
      static_assert((std::is_const_v<Get> && ...), "a const world is only read: its loops name const components");
    }

    template<typename... Get, typename... Excluded, typename... Changes, typename Function>
    void parallelEachOf(internal::List<Get...> get, internal::List<Excluded...> without,
                        internal::List<Changes...> changes, const Columns<Get...> &columns,
                        const Columns<Excluded...> &excluded, const Columns<Changes...> &changed, uint32_t since,
                        Function &function, size_t grain) const {
      const uint32_t pages = m_entities.pageCount();
      // A thread for every so many entities: a page with few entities in it
      // is not worth waking one up.
      const size_t helpers =
          countUpTo(columns, pages, threading::threadSlots() * ENTITIES_PER_THREAD) / ENTITIES_PER_THREAD;
      // Also with no helper: whether one joins is not up to the caller.
      [[maybe_unused]] const internal::ParallelRun run = parallelRun(true);
      threading::parallelFor(pages, grain, helpers, [&](size_t first, size_t last) {
        eachInPages(get, without, changes, columns, excluded, changed, since, static_cast<uint32_t>(first),
                    static_cast<uint32_t>(last), function);
      });
    }

    // How many entities of the first pages handed out have all of the
    // components, at most. Stops counting at the limit.
    template<typename... Each>
    [[nodiscard]] size_t countUpTo(const std::tuple<Each...> &columns, uint32_t pages, size_t limit) const {
      size_t count = 0;
      for (uint32_t place = 0; place < pages && count < limit; ++place) {
        const uint32_t number = m_entities.pageAt(place);
        count += std::apply(
            [number](const auto *...each) {
              return std::min({[&]() -> uint32_t { return each->page(number).count; }()...});
            },
            columns);
      }
      return count;
    }

    // column for a type from NEAR_COMPONENT_TYPES on, out of the loops that
    // look up a column.
    template<typename Type>
    SC_NOINLINE SC_COLD internal::Column<Type> &farColumn(size_t index) {
      std::atomic<internal::ColumnBase *> &slot = farSlotAt(index);
      if (internal::ColumnBase *found = slot.load(std::memory_order_acquire)) [[likely]] {
        return static_cast<internal::Column<Type> &>(*found);
      }
      return makeColumn<Type>(slot);
    }

    // Out of line: column is called wherever a component is looked up, and
    // with this inlined into a loop of get the loop took 16 % longer (clang,
    // the get benchmark of tests/ecs_compare).
    template<typename Type>
    [[gnu::noinline]] internal::Column<Type> &makeColumn(std::atomic<internal::ColumnBase *> &slot) {
      std::scoped_lock lock{m_columnMutex};
      if (internal::ColumnBase *found = slot.load(std::memory_order_relaxed)) {
        return static_cast<internal::Column<Type> &>(*found);
      }
      const size_t count = m_columnCount.load(std::memory_order_relaxed);
      m_listCommitted.reach(reinterpret_cast<std::byte *>(m_columnList.data()),
                            (count + 1) * sizeof(internal::ColumnBase *));
      // Owned until the push, which may throw.
      std::unique_ptr<internal::Column<Type>> owned{new internal::Column<Type>{m_pages}};
      m_columnPages.push_back(owned->headerPages());
      auto *const made = owned.release();
      m_columnList[count] = made;
      m_columnCount.store(count + 1, std::memory_order_release);
      slot.store(made, std::memory_order_release);
      return *made;
    }

    // The values of a page as the function gets them: const for a component
    // that is only read, null for one without members.
    template<typename Component>
    static auto valuesOf(const ColumnOf<Component>::Page &page) noexcept {
      if constexpr (!ColumnOf<Component>::HAS_VALUE) {
        return nullptr;
      } else {
        return static_cast<Component *>(page.values);
      }
    }

    // The pages from place first to before place last in the row of pages
    // handed out, see EntityAllocator::pageAt. An excluded component the
    // world never had is one no entity has.
    //
    // With Changed terms, only the words of a page whose ticks are after
    // since in all of their columns, which the entities must have as well.
    // A component taken to write is marked changed in every word the loop
    // goes through, if its column tracks changes.
    template<typename... Get, typename... Excluded, typename... Changes, typename Function>
    void eachInPages(internal::List<Get...>, internal::List<Excluded...>, internal::List<Changes...>,
                     const Columns<Get...> &columns, const Columns<Excluded...> &excluded,
                     const Columns<Changes...> &changed, [[maybe_unused]] uint32_t since, uint32_t first, uint32_t last,
                     Function &function) const {
      static_assert(sizeof...(Get) != 0, "a loop needs a component to go through");
      [&]<size_t... G, size_t... X, size_t... C>(std::index_sequence<G...>, std::index_sequence<X...>,
                                                 std::index_sequence<C...>) {
        internal::LoopWatcher<sizeof...(Get) + sizeof...(Excluded) + sizeof...(Changes)> watcher{
            {&slotOf<Get>()..., &slotOf<Excluded>()..., &slotOf<Changes>()...}};
        for (uint32_t place = first; place < last; ++place) {
          const uint32_t number = m_entities.pageAt(place);
          const std::tuple pages{std::get<G>(columns)->page(number)...};
          if ((!std::get<G>(pages) || ...)) {
            // No entity of this page has all of them.
            continue;
          }
          const std::tuple changes{std::get<C>(changed)->page(number)...};
          if ((!std::get<C>(changes) || ...)) {
            continue;
          }
          // The words with changes, all of them without Changed terms.
          const uint64_t changedWords = (~uint64_t{0} & ... & std::get<C>(changed)->changedWords(number, since));
          if (changedWords == 0) {
            continue;
          }
          const std::tuple without{(std::get<X>(excluded) != nullptr ? std::get<X>(excluded)->page(number)
                                                                     : typename ColumnOf<Excluded>::Page{})...};
          const std::tuple values{valuesOf<Get>(std::get<G>(pages))...};
          const uint32_t base = number << PAGE_BITS;

          using Components = decltype(std::tuple_cat(internal::componentOn(std::get<G>(values), uint32_t{0})...));
          constexpr bool WITH_ENTITY = internal::takesEntity<Function, Components>;
          [[maybe_unused]] const uint32_t *generations = WITH_ENTITY ? m_entities.generation(base) : nullptr;

          // values by copy, not by reference: taken by reference, the tuple
          // had its address taken and stayed on the stack, and every asm with
          // a "memory" clobber in the function (benchmark::DoNotOptimize)
          // reloaded both page pointers from it for each entity. By copy they
          // stay in registers. IterateTwoComponents of ecs_benchmark, GCC 16,
          // 1M entities: 744 instead of 232 µs; with a body that writes the
          // components unchanged (0.158 ns per entity either way).
          //
          // Inlined: Clang called this for every entity otherwise where the
          // function takes Commands, and the churn of ecs_compare with 1M
          // entities on all threads took 139 instead of 134 µs a frame. Its
          // systems (Position and Velocity, Health) took 4 % longer on one
          // thread and 4-10 % on all threads, though Clang inlined this into
          // them either way; why was not found. Iterating 2 components on
          // every 2nd entity of 100K, on one thread, took 3.5 % less. GCC the
          // same either way.
          const auto call = [&function, &watcher, values, base, generations](uint32_t slot) SC_FORCE_INLINE_LAMBDA {
            watcher.at(base + slot);
            if constexpr (WITH_ENTITY) {
              std::apply(function, std::tuple_cat(std::tuple{makeEntity(base + slot, generations[slot])},
                                                  internal::componentOn(std::get<G>(values), slot)...));
            } else {
              // Null here. Captured anyway so that there is one lambda for
              // both; this use keeps -Wunused-lambda-capture quiet.
              static_cast<void>(generations);
              std::apply(function, std::tuple_cat(internal::componentOn(std::get<G>(values), slot)...));
            }
          };

          // Also with Changed terms where every word changed: word by word,
          // a page of which every tenth entity changed took 98 to 120 µs per
          // 1M entities instead of 70 to 86 for all of them.
          if (changedWords == ~uint64_t{0} && ((std::get<G>(pages).count == PAGE_SIZE) && ...) &&
              ((std::get<C>(changes).count == PAGE_SIZE) && ...) && (!std::get<X>(without) && ...)) {
            eachInFullPage(call);
            (touchWords<Get>(std::get<G>(columns), number, ~uint64_t{0}), ...);
            continue;
          }

          // The entities of a word: with all of the components, without the
          // excluded ones. Relaxed, also where the CPU orders less than x86
          // does: no thread adds to or removes from the columns a loop names
          // on other entities while it runs, see the rule at each, so every
          // bit read here and the value behind it were made before the loop
          // started, and parallelFor hands them on (the job stored with
          // release, loaded with acquire by every thread that joins). While
          // it runs, only the thread of a page changes its bits.
          const auto maskOf = [&](uint32_t word) {
            uint64_t mask = (std::get<G>(pages).mask[word].load(std::memory_order_relaxed) & ...);
            ((mask &=
              std::get<X>(without) ? ~std::get<X>(without).mask[word].load(std::memory_order_relaxed) : ~uint64_t{0}),
             ...);
            ((mask &= std::get<C>(changes).mask[word].load(std::memory_order_relaxed)), ...);
            return mask;
          };
          const uint64_t words =
              (std::get<G>(pages).summary & ...) & (~uint64_t{0} & ... & std::get<C>(changes).summary) & changedWords;
          eachInWords(words, maskOf, call);
          (touchWords<Get>(std::get<G>(columns), number, words), ...);
        }
      }(std::index_sequence_for<Get...>{}, std::index_sequence_for<Excluded...>{},
        std::index_sequence_for<Changes...>{});
    }

    // The words a loop went through, for a component it takes to write in a
    // column that tracks changes.
    template<typename Component>
    static void touchWords(const ColumnOf<Component> *column, uint32_t number, uint64_t words) noexcept {
      if constexpr (!std::is_const_v<Component>) {
        if (column->tracksChanges()) [[unlikely]] {
          column->touchWords(number, words);
        }
      }
    }

    // Every entity of a page: one loop the compiler turns into SIMD code.
    template<typename Call>
    static void eachInFullPage(const Call &call) {
      for (uint32_t slot = 0; slot < PAGE_SIZE; ++slot) {
        call(slot);
      }
    }

    // Only the words that may have a bit in every column: a page with a few
    // entities is not gone through word by word. With one entity a loop took
    // 55 ns instead of 11, nearly all of it for the 64 words (the update of 7
    // systems in ecs_benchmark, 395 ns before, 77 ns after).
    template<typename MaskOf, typename Call>
    static void eachInWords(uint64_t words, const MaskOf &maskOf, const Call &call) {
      for (; words != 0; words &= words - 1) {
        const auto word = static_cast<uint32_t>(std::countr_zero(words));
        eachInMask(maskOf(word), word * 64, call);
      }
    }

    // The entities of one word, the first of them at the slot first.
    template<typename Call>
    static void eachInMask(uint64_t mask, uint32_t first, const Call &call) {
      if (mask == ~uint64_t{0}) {
        // A full word: a loop without a search, like a full page.
        for (uint32_t slot = first; slot < first + 64; ++slot) {
          call(slot);
        }
        return;
      }
      for (; mask != 0; mask &= mask - 1) {
        call(first + static_cast<uint32_t>(std::countr_zero(mask)));
      }
    }

    internal::EntityAllocator m_entities;
    Pages m_pages;

    static_assert(sizeof(std::atomic<internal::ColumnBase *>) == sizeof(internal::ColumnBase *));
    static constexpr size_t FAR_COMPONENT_TYPES = internal::MAX_COMPONENT_TYPES - internal::NEAR_COMPONENT_TYPES;
    static constexpr size_t FAR_BYTES = sizeof(internal::ColumnBase *) * FAR_COMPONENT_TYPES;
    static constexpr size_t LIST_BYTES = sizeof(internal::ColumnBase *) * 2 * internal::MAX_COMPONENT_TYPES;
    static constexpr size_t SETS_BYTES = sizeof(std::atomic<uint32_t>) * internal::MAX_COMPONENT_SETS;
    static constexpr size_t TABLE_BYTES = FAR_BYTES + LIST_BYTES + SETS_BYTES;
    // No word of a kill page yet, for destroyQuietly: past every index / 64.
    static constexpr uint32_t NO_WORD = ~uint32_t{0};
    // For every page there may be.
    static constexpr size_t KILL_PLACE_BYTES = (size_t{1} << (INDEX_BITS - PAGE_BITS)) * sizeof(uint32_t);
    // The places in a page of the OS, given their memory together.
    static constexpr uint32_t KILL_BLOCK_PAGES = memory::OS_PAGE_SIZE / sizeof(uint32_t);
    static constexpr size_t KILL_BLOCKS = KILL_PLACE_BYTES / memory::OS_PAGE_SIZE;

    // The column of every component type used with this world, at
    // internal::componentIndex. An entry is written once, under the mutex, and
    // read without a lock by all threads.
    std::array<std::atomic<internal::ColumnBase *>, internal::NEAR_COMPONENT_TYPES> m_columns{};
    // Reserved addresses for the three below, one after the other. They have
    // room for every component type and set there may be, but only the parts
    // in use get memory: a world costs the same however high the limit is.
    void *m_table = nullptr;
    // The same for the types from NEAR_COMPONENT_TYPES on.
    std::span<std::atomic<internal::ColumnBase *>> m_farColumns;
    // All columns in the order they were made, for what goes through all.
    std::span<internal::ColumnBase *> m_columnList;
    // The area of every set of components, at internal::setIndex; 0 for none
    // yet. Written once, under m_columnMutex.
    std::span<std::atomic<uint32_t>> m_setAreas;
    // How far each of the three has its memory. Mutable: a const lookup of a
    // far column may be the first to touch its slot.
    mutable internal::CommittedStart m_farCommitted{FAR_BYTES};
    internal::CommittedStart m_listCommitted{LIST_BYTES};
    internal::CommittedStart m_setsCommitted{SETS_BYTES};
    std::atomic<size_t> m_columnCount{0};
    // Held while a column or the area of a set is made.
    std::mutex m_columnMutex;
    // The area the next set of components gets.
    uint32_t m_nextArea = internal::EntityAllocator::FIRST_AREA;
    // For destroy of many entities, kept from one to the next: the kill masks
    // of the pages it touches, and for every page its place among them plus
    // one, reserved for every page the first time and with memory only where
    // pages are used. A std::vector of them filled 4 MiB with 2^20 pages.
    std::vector<internal::KillPage> m_killPages;
    uint32_t *m_killPlace = nullptr;
    // A bit for every block of m_killPlace that has its memory.
    std::array<uint64_t, KILL_BLOCKS / 64> m_killBlocks{};
    // For destroy of many entities on the pool: the entities by page, the
    // indices each page gave back, and how many.
    internal::PageSort<const Entity> m_destroySort;
    std::vector<uint32_t> m_freed;
    std::vector<uint32_t> m_freedCounts;
    std::vector<std::span<const uint32_t>> m_freedPages;
    // The global values, at internal::globalIndex; null for a type the world
    // has none of.
    std::vector<std::shared_ptr<void>> m_globals;
    std::vector<std::string_view> m_globalNames;
    std::vector<internal::HookAccess> m_hookAccess;
    uint64_t m_hookVersion = 0;
    // The columns with onRemove hooks.
    std::vector<internal::ColumnBase *> m_removeHooked;
    std::atomic<uint32_t> m_clock{1};
    const uint64_t m_id = internal::nextWorldId.fetch_add(1, std::memory_order_relaxed);
    // Where the columns of m_columnList keep their headers, in the same
    // order, see ColumnPages. Grown under m_columnMutex; destroy reads it,
    // next to which nothing makes a column.
    std::vector<internal::ColumnPages> m_columnPages;
#ifndef NDEBUG
    // Parallel loops and stages running now, see assertAlone.
    mutable std::atomic<uint32_t> m_parallelRuns{0};
    // Creates and destroys running now, see Watch.
    mutable std::atomic<uint32_t> m_creates{0};
    mutable std::atomic<uint32_t> m_destroys{0};
#endif

    // The onAdd hooks of the component for every entity of the span that has
    // it, made by create.
    template<typename Component>
    void addedAll(std::span<const Entity> entities) {
      ColumnOf<Component> &column = this->column<Component>();
      if (!column.hasAddHooks()) [[likely]] {
        return;
      }
      for (const Entity entity: entities) {
        if (column.contains(indexOf(entity))) {
          column.added(entity);
        }
      }
    }
  };

} // namespace sc::ecs
