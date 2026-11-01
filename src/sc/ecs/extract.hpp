#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "sc/threading/threading.hpp"

#include "world.hpp"

// Copies components from one world into another, for a world that renders what a
// world that simulates has computed. Nothing in a world ever moves, so an entity
// has the same index, generation and slot in both, and a handle means the same.
//
//   World simulation;
//   World render[2];
//   Extractor<Transform, Sprite> extractors[2]{Extractor<Transform, Sprite>{render[0]},
//                                              Extractor<Transform, Sprite>{render[1]}};
//   simulation.trackChanges<Transform>();        // copies only what changed, if tracked
//
//   extractors[next].extract(simulation);        // at a schedule point: all that blocks
//   std::swap(next, current);                    // to interpolate from one to the other
//
// One target holds what it took last, so two of them taken in turns hold the last
// two ticks, with nothing copied for that: each only catches up with what changed
// since it was last taken.
namespace sc::ecs {

  // Keeps one world in step with another, for the components named.
  //
  // The target only follows: it must make no entity, or its pages no longer are
  // those of the world it follows, which extract says with std::logic_error, also
  // for a target that has entities at the first one, or more pages than another
  // world it is then made to follow. One Extractor per target. World::alive gives
  // what the other world had at the extract. Reading is what it is for. Components
  // it writes itself of the kinds named are overwritten or not, depending on what
  // changed in the world it follows; see below for what a debug build says to that.
  //
  // Other components of its own are its own to keep, on the entities it knows from
  // there, as resources or what belongs to the GPU: they go when their entity is
  // gone from the other world, with their onRemove hooks.
  //
  // World::onAdd and onRemove of the target run for what came and went since the
  // last extract, also where a new entity has taken the slot of one that went, which
  // the masks alone do not show; onRemove with the old handle and the old value
  // first, then onAdd with the new ones, whose values are there by then. Of a
  // component with hooks extract goes through the page's every entity, otherwise it
  // does not. They run on several threads at once, a page each, and must not throw.
  // With two targets taken in turns, each runs its own: hooks go on one of them. No
  // hook says that a value changed: Changed<Component> in the target says that, for
  // every 64 entities, if it tracks changes.
  //
  // Components must be trivially copyable. With a column that tracks changes
  // (World::trackChanges, since before the last extract) only the words that changed
  // are copied, with the same limits as SaveCopy::Changed: a write through a
  // reference kept from before an extract is not seen, and a loop that takes a
  // component to write marks all it goes through. A debug build compares such a
  // column with what it follows after the copying, and throws std::logic_error if
  // they differ: such a write, or one in the target, also of an onAdd hook. The next
  // extract then copies all of it.
  template<typename... Components>
  class Extractor {
    static_assert(sizeof...(Components) != 0);
    static_assert((std::is_trivially_copyable_v<Components> && ...), "sc::ecs: a component is copied as bytes");

    using PagesOfColumns = std::array<std::vector<uint32_t>, sizeof...(Components)>;

  public:
    // Keeps a reference to it.
    explicit Extractor(World &target) : m_target(target) {}

    // A warm under way has to end first: it uses the target.
    ~Extractor() { stopWarming(); }

    Extractor(const Extractor &) = delete;
    Extractor &operator=(const Extractor &) = delete;

    // Nothing may run on either world next to it. The copying runs on the calling
    // thread and at most helpers threads of the pool, a page each. A warm under way
    // stops after the page it is at; what it has not fetched comes as it would have.
    void extract(World &from, size_t helpers = SIZE_MAX) {
      stopWarming();
      // Before the first one it must have nothing, or its pages only look the same.
      const uint32_t pagesBefore = m_target.pageCount();
      if ((!m_everExtracted && pagesBefore != 0) || !m_target.mirrorPages(from)) {
        throw std::logic_error("sc::ecs: the target of an Extractor made entities of its own or followed another");
      }
      const auto ownColumns = [&] {
        std::vector<internal::ColumnBase *> own;
        const std::array<const internal::ColumnBase *, sizeof...(Components)> named{
            &m_target.template column<Components>()...};
        for (internal::ColumnBase *const column: m_target.columns()) {
          if (std::ranges::find(named, column) == named.end()) {
            own.push_back(column);
          }
        }
        return own;
      };
      const bool goesOn = m_extracted && m_worldId == from.id() && from.tick() - m_since < MAX_TICKS_APART;
      m_extracted = false;
      const std::tuple<World::ColumnOf<Components> &...> sources{from.template column<Components>()...};
      const std::tuple<World::ColumnOf<Components> &...> targets{m_target.template column<Components>()...};
      std::array<const uint32_t *, sizeof...(Components)> since{};
      for (size_t i = 0; i < since.size(); ++i) {
        since[i] = goesOn && m_tracked[i] ? &m_since : nullptr;
      }
      std::vector<uint32_t> numbers;
      from.pageNumbers(numbers);
      // What goes first, while the handles of the target are as they were. Only if
      // somebody could notice: for an extract without hooks or components of its own,
      // comparing the generations of every page would be all this does.
      const std::vector<internal::ColumnBase *> own = ownColumns();
      const bool hooked = [&]<size_t... Is>(std::index_sequence<Is...>) {
        return (std::get<Is>(targets).hasHooks() || ...);
      }(std::index_sequence_for<Components...>{});
      if (pagesBefore != 0 && (hooked || !own.empty())) {
        std::vector<std::vector<Entity>> dead(pagesBefore);
        threading::parallelFor(pagesBefore, 1, helpers, [&](size_t first, size_t last) {
          for (size_t place = first; place < last; ++place) {
            const uint32_t number = numbers[place];
            const uint32_t *const before = m_target.pageGenerations(number);
            const uint32_t *const after = from.pageGenerations(number);
            [&]<size_t... Is>(std::index_sequence<Is...>) {
              (..., (std::get<Is>(targets).hasHooks()
                         ? std::get<Is>(targets).mirrorRemoved(std::get<Is>(sources), number, before, after)
                         : void()));
            }(std::index_sequence_for<Components...>{});
            if (!own.empty() && !std::equal(before, before + PAGE_SIZE, after)) {
              for (uint32_t slot = 0; slot < PAGE_SIZE; ++slot) {
                if (before[slot] != after[slot]) {
                  dead[place].push_back(makeEntity((number << PAGE_BITS) + slot, before[slot]));
                }
              }
            }
          }
        });
        // On this thread: these columns are not kept apart by page here.
        for (const std::vector<Entity> &entities: dead) {
          for (const Entity entity: entities) {
            for (internal::ColumnBase *const column: own) {
              column->runRemoved(entity);
              column->eraseAlone(indexOf(entity));
            }
          }
        }
      }
      std::atomic<size_t> copied{0};
      threading::parallelFor(numbers.size(), 1, helpers, [&](size_t first, size_t last) {
        size_t bytes = 0;
        for (size_t place = first; place < last; ++place) {
          m_target.mirrorGeneration(from, static_cast<uint32_t>(place));
          [&]<size_t... Is>(std::index_sequence<Is...>) {
            ((bytes += std::get<Is>(targets).mirrorPage(std::get<Is>(sources), numbers[place], since[Is],
                                                                m_target.pageGenerations(numbers[place]))),
             ...);
          }(std::index_sequence_for<Components...>{});
        }
        copied.fetch_add(bytes, std::memory_order_relaxed);
      });
      m_copiedBytes = copied.load(std::memory_order_relaxed);
#ifndef NDEBUG
      [&]<size_t... Is>(std::index_sequence<Is...>) {
        (..., (since[Is] != nullptr && !allSame(std::get<Is>(sources), std::get<Is>(targets), numbers)
                   ? throw std::logic_error("sc::ecs: a write the ticks do not show, through a reference kept since an "
                                            "extract, or one in the target of an Extractor?")
                   : void()));
      }(std::index_sequence_for<Components...>{});
#endif
      [&]<size_t... Is>(std::index_sequence<Is...>) {
        ((m_tracked[Is] = std::get<Is>(sources).tracksChanges()), ...);
      }(std::index_sequence_for<Components...>{});
      // What is written from here on has a later tick.
      m_since = from.advanceTick() - 1;
      m_worldId = from.id();
      m_extracted = true;
      m_everExtracted = true;
    }

    // Runs on the background lane, as warm says: fetches the memory the next extract
    // would otherwise fetch itself. Takes what pages there are now on this thread, so
    // the world it follows may go on; the target may not be used until it is done, but
    // for extract and the destructor, which stop it. Until the job has run or is gone,
    // those two wait for it: on the thread that holds a job which never runs, for good.
    //
    //   tasks.spawn(extractor.warmJob(simulation), [](Commands commands) { ... });
    class WarmJob {
    public:
      WarmJob(WarmJob &&other) noexcept :
          m_extractor(std::exchange(other.m_extractor, nullptr)), m_generations(std::move(other.m_generations)),
          m_values(std::move(other.m_values)) {}
      WarmJob(const WarmJob &) = delete;
      WarmJob &operator=(const WarmJob &) = delete;
      WarmJob &operator=(WarmJob &&) = delete;
      ~WarmJob() { finish(); }

      void operator()() {
        const Finish finished{*this};
        m_extractor->fetch(m_generations, m_values);
      }

    private:
      friend class Extractor;

      struct Finish {
        WarmJob &job;
        explicit Finish(WarmJob &to) noexcept : job(to) {}
        Finish(const Finish &) = delete;
        Finish &operator=(const Finish &) = delete;
        ~Finish() { job.finish(); }
      };

      WarmJob(Extractor &extractor, std::vector<uint32_t> generations, PagesOfColumns values) noexcept :
          m_extractor(&extractor), m_generations(std::move(generations)), m_values(std::move(values)) {}

      void finish() noexcept {
        if (m_extractor != nullptr) {
          std::exchange(m_extractor, nullptr)->endWarming();
        }
      }

      Extractor *m_extractor;
      std::vector<uint32_t> m_generations;
      PagesOfColumns m_values;
    };

    [[nodiscard]] WarmJob warmJob(World &from) {
      stopWarming();
      std::vector<uint32_t> numbers;
      from.pageNumbers(numbers);
      PagesOfColumns values;
      [&]<size_t... Is>(std::index_sequence<Is...>) {
        (..., [&] {
          const World::ColumnOf<Components> &source = from.template column<Components>();
          for (const uint32_t number: numbers) {
            if (source.page(number)) {
              values[Is].push_back(number);
            }
          }
          // Made here: only this thread may add a column.
          static_cast<void>(m_target.template column<Components>());
        }());
      }(std::index_sequence_for<Components...>{});
      m_stopWarming.store(false, std::memory_order_relaxed);
      m_warming.store(true, std::memory_order_release);
      return WarmJob{*this, std::move(numbers), std::move(values)};
    }

    [[nodiscard]] threading::BackgroundTask<void> warm(World &from) { return threading::spawn(warmJob(from)); }

    // How many bytes of components the last extract copied.
    [[nodiscard]] size_t copiedBytes() const noexcept { return m_copiedBytes; }

  private:
    void stopWarming() noexcept {
      m_stopWarming.store(true, std::memory_order_relaxed);
      m_warming.wait(true, std::memory_order_acquire);
    }

    void endWarming() noexcept {
      m_warming.store(false, std::memory_order_release);
      m_warming.notify_all();
    }

    void fetch(const std::vector<uint32_t> &generations, const PagesOfColumns &values) {
      const auto stopped = [&] { return m_stopWarming.load(std::memory_order_relaxed); };
      for (const uint32_t number: generations) {
        if (stopped()) {
          return;
        }
        m_target.warmMirror(number);
      }
      [&]<size_t... Is>(std::index_sequence<Is...>) {
        (..., [&] {
          World::ColumnOf<Components> &column = m_target.template column<Components>();
          // At once, not when the pages reach the size: that moves what they have.
          column.expect(values[Is].size() * size_t{PAGE_SIZE});
          for (const uint32_t number: values[Is]) {
            if (stopped()) {
              return;
            }
            column.warmPage(number);
          }
        }());
      }(std::index_sequence_for<Components...>{});
    }

#ifndef NDEBUG
    // Whether every component of the column is what the other one has.
    template<typename Column>
    [[nodiscard]] static bool allSame(const Column &from, const Column &to, const std::vector<uint32_t> &numbers) {
      for (const uint32_t number: numbers) {
        const auto source = from.page(number);
        const auto target = to.page(number);
        if (!source || !target) {
          if (static_cast<bool>(source) != static_cast<bool>(target)) {
            return false;
          }
          continue;
        }
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          const uint64_t mask = source.mask[word].load(std::memory_order_relaxed);
          if (mask != target.mask[word].load(std::memory_order_relaxed)) {
            return false;
          }
          if constexpr (Column::HAS_VALUE) {
            for (uint64_t bits = mask; bits != 0; bits &= bits - 1) {
              const size_t slot = (size_t{word} * 64) + static_cast<size_t>(std::countr_zero(bits));
              if (std::memcmp(static_cast<const void *>(source.values + slot),
                              static_cast<const void *>(target.values + slot), sizeof(*source.values)) != 0) {
                return false;
              }
            }
          }
        }
      }
      return true;
    }
#endif

    // changedWords compares up to 2^31 ticks apart: half of that, as a save does.
    static constexpr uint32_t MAX_TICKS_APART = uint32_t{1} << 30;

    World &m_target;
    bool m_extracted = false;
    bool m_everExtracted = false;
    uint64_t m_worldId = 0;
    uint32_t m_since = 0;
    std::array<bool, sizeof...(Components)> m_tracked{};
    size_t m_copiedBytes = 0;
    std::atomic<bool> m_warming{false};
    std::atomic<bool> m_stopWarming{false};
  };

} // namespace sc::ecs
