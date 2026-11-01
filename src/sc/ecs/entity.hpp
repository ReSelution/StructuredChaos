#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "sc/memory/virtual_memory.hpp"
#include "sc/threading/threading.hpp"
#include "sc/util/macros.hpp"

namespace sc::ecs {

  // An entity: the index its components are stored at and, above it, the
  // generation of that index, which tells the entity apart from earlier ones
  // that had the same index.
  //
  // The bits are split up here and nowhere else. Where in the index an entity
  // lies says which area it was made in, see EntityAllocator.
  enum class Entity : uint64_t {};

  inline constexpr unsigned INDEX_BITS = 32;

  // Components are stored in pages of this many entities. Threads that work
  // on different pages share nothing.
  inline constexpr unsigned PAGE_BITS = 12;
  inline constexpr uint32_t PAGE_SIZE = uint32_t{1} << PAGE_BITS;

  // No entity has this index or a higher one, so there are never more
  // entities than this at a time. It is what every column reserves addresses
  // for. All of the index but its last page: the index of null lies in it
  // and above every other one, and the end of a page is still a uint32_t.
  inline constexpr uint32_t INDEX_LIMIT = ~uint32_t{0} - PAGE_SIZE + 1;

  [[nodiscard]] constexpr uint32_t indexOf(Entity entity) noexcept {
    return static_cast<uint32_t>(static_cast<uint64_t>(entity));
  }

  [[nodiscard]] constexpr uint32_t generationOf(Entity entity) noexcept {
    return static_cast<uint32_t>(static_cast<uint64_t>(entity) >> INDEX_BITS);
  }

  [[nodiscard]] constexpr Entity makeEntity(uint32_t index, uint32_t generation) noexcept {
    return Entity{(uint64_t{generation} << INDEX_BITS) | index};
  }

  // No entity has this value.
  inline constexpr Entity null{~uint64_t{0}};

  // Says that an entity is unlike most others: world.create(rare). Such
  // entities get their indices from an area of their own, where they are
  // among themselves. A component that only they have then needs memory for
  // their few pages and not for pages all over the world.
  //
  // Rare is one fixed area without a set: all rare entities share it,
  // whatever components they get, so players, bosses and cameras made this
  // way lie mixed in the same pages. When the components are known at
  // create, a set does better: world.create<Player>() or
  // world.create(Player{...}) gives every set an area of its own. Rare is
  // for the few entities whose components are not known yet when they are
  // made.
  struct Rare {};
  inline constexpr Rare rare{};

} // namespace sc::ecs

namespace sc::ecs::internal {

  // What an EntityAllocator knows, independent of the threads that used it,
  // see EntityAllocator::save and restore.
  struct AllocatorState {
    // An area that has pages. One without pages has nothing to keep: its
    // cursor is still where it started, and it is made again with its first
    // entity.
    struct Area {
      uint32_t number = 0;
      // The page it looks at first for its next one.
      uint32_t cursor = 0;
      // Handed out next from the back, as those of a chunk: what destroy gave
      // back, then what threads held and never handed out.
      std::vector<uint32_t> free;
    };

    // Every page in the order it was handed out, and its area.
    std::vector<uint32_t> pages;
    std::vector<uint16_t> owners;
    // PAGE_SIZE for every page, in the order of pages.
    std::vector<uint32_t> generations;
    // By number.
    std::vector<Area> areas;
  };

  // Hands out entities and knows which ones exist.
  //
  // The indices come a page at a time from areas: every set of components
  // the world makes entities with gets an area of its own, so that entities
  // with the same components lie together in the same pages. Area k starts
  // at the page whose number is k with its PAGE_NUMBER_BITS bits in reverse
  // order: 0, half of all pages, a quarter, three quarters, an eighth and so
  // on. Every new area halves the largest gap left, so the areas lie as far
  // apart as their count allows, without a fixed distance (the van der
  // Corput sequence). An area that runs into a page of another one goes on
  // with the next free page behind it, as the block groups of ext4 do.
  // Area COMMON_AREA is that of entities made without components, RARE_AREA
  // that of world.create(rare).
  //
  // Every thread has a page of its own per area to take new indices from,
  // and takes another one when that is used up. Indices that destroy gives
  // back go to the area of their page.
  //
  // create and valid are safe from any thread at any time. The threads of the
  // pool and the thread that set it up need no lock for it, every other thread
  // takes turns with the others of its kind for a new index. destroy must have
  // nothing running next to it.
  class EntityAllocator {
  public:
    static constexpr size_t MAX_THREADS = 128;

  private:
    // The generations of this many indices are kept in one piece.
    static constexpr unsigned BLOCK_BITS = 16;
    static constexpr uint32_t BLOCK_SIZE = uint32_t{1} << BLOCK_BITS;
    // A block starts on a cache line.
    static constexpr std::align_val_t BLOCK_ALIGN{64};
    // Also for the indices from INDEX_LIMIT on, which share a block with
    // those below it.
    static constexpr size_t BLOCK_COUNT = size_t{1} << (INDEX_BITS - BLOCK_BITS);
    // The bits of a page number, and how many pages may be handed out: all
    // but the last one, see INDEX_LIMIT.
    static constexpr unsigned PAGE_NUMBER_BITS = INDEX_BITS - PAGE_BITS;
    static constexpr uint32_t PAGE_COUNT = INDEX_LIMIT >> PAGE_BITS;

    // Indices destroy gave back, in the order it gave them, one OS page.
    struct Chunk {
      static constexpr uint32_t CAPACITY = ((4 * memory::OS_PAGE_SIZE) - 16) / sizeof(uint32_t);

      // The next one on the stack of empty chunks, see FreeList::recycle.
      Chunk *next = nullptr;
      uint32_t count = 0;
      uint32_t indices[CAPACITY];
    };
    static_assert(sizeof(Chunk) == 4 * memory::OS_PAGE_SIZE);

    // The indices a thread hands out next, which nobody else has: those of
    // its page from next to end, and before them the first left of a chunk
    // it took from the free list.
    struct alignas(64) Share {
      uint32_t next = 0;
      uint32_t end = 0;
      Chunk *chunk = nullptr;
      uint32_t left = 0;
    };

    // The indices destroy gave back, to be handed out again, in chunks: a
    // thread takes a whole chunk with one fetch_sub and hands its indices
    // out without another atomic. One list with a fetch_sub per index made
    // every creating thread write the same cache line: 100K entities with 2
    // components created in a world emptied before took 5.3 ms on 16 threads
    // against 1.17 ms on one. The cost: a chunk a thread holds is not there
    // for the others, at most CAPACITY indices per thread and area, as the
    // rest of the page a thread holds.
    struct FreeList {
      FreeList() = default;
      FreeList(const FreeList &) = delete;
      FreeList &operator=(const FreeList &) = delete;
      ~FreeList() {
        for (Chunk *chunk: all) {
          delete chunk;
        }
      }

      // How many chunks are left to hand out, from the back of chunks. Below
      // zero when several threads went for the last one.
      alignas(64) std::atomic<int64_t> left{0};
      // The chunks threads have emptied, for give to fill again.
      std::atomic<Chunk *> empty{nullptr};
      // Only changed by give, so take reads it without a lock. All of them
      // full but the last one.
      std::vector<Chunk *> chunks;
      // Where add writes in the last chunk, and its end; its count is
      // written by close. A pointer and an end as in a vector: with the count
      // of the last chunk read for every index, World::destroy(span) of 100K
      // entities took 455 instead of 326 µs.
      uint32_t *fill = nullptr;
      uint32_t *fillEnd = nullptr;
      // The last chunk, and how many there are, for give one index at a
      // time: looked up in chunks, destroying 100K entities one by one took
      // 13 instead of 6 instructions more per entity than the list of
      // single indices.
      Chunk *last = nullptr;
      int64_t published = 0;
      // Every chunk the list made, wherever it is now.
      std::vector<Chunk *> all;

      // Takes a chunk into the share. False if there is none.
      [[nodiscard]] bool take(Share &share) noexcept {
        // Read first: once nothing is left, no thread writes this any more.
        if (left.load(std::memory_order_acquire) <= 0) {
          return false;
        }
        const int64_t before = left.fetch_sub(1, std::memory_order_acq_rel);
        if (before <= 0) {
          return false;
        }
        share.chunk = chunks[static_cast<size_t>(before - 1)];
        share.left = share.chunk->count;
        return true;
      }

      // A chunk whose indices the thread has all handed out, for give to
      // fill again. Only give takes chunks off the stack, never next to a
      // take, so a chunk cannot come back meanwhile (no ABA).
      void recycle(Chunk *chunk) noexcept {
        Chunk *head = empty.load(std::memory_order_relaxed);
        do {
          chunk->next = head;
        } while (!empty.compare_exchange_weak(head, chunk, std::memory_order_release, std::memory_order_relaxed));
      }

      // Must have nothing running next to it. Inlined, see destroy.
      SC_FORCE_INLINE void give(uint32_t index) {
        open();
        add(index);
        close();
      }

      // give for many indices: open, add each, close. Must have nothing
      // running next to it from open to close.
      void open() {
        // The chunks take took since the last time belong to their threads.
        const int64_t kept = std::max<int64_t>(left.load(std::memory_order_relaxed), 0);
        if (kept < published) [[unlikely]] {
          chunks.resize(static_cast<size_t>(kept));
          refill();
        }
      }
      SC_FORCE_INLINE void add(uint32_t index) {
        if (fill == fillEnd) [[unlikely]] {
          extend();
        }
        // extend leaves it in a chunk, which the analyzer of clang-tidy does
        // not follow.
        assert(fill != nullptr);
        *fill++ = index;
      }
      void close() {
        if (last != nullptr) {
          last->count = static_cast<uint32_t>(fill - last->indices);
        }
        left.store(published, std::memory_order_release);
      }

      // How many indices there are from open on: every chunk is full but
      // the last one.
      [[nodiscard]] size_t filled() const noexcept {
        return chunks.empty() ? 0 : ((chunks.size() - 1) * Chunk::CAPACITY) + chunks.back()->count;
      }
      // Makes it hold count indices from open on, the new ones at the
      // places filled() had nothing, to be written with copy.
      void grow(size_t count) {
        while (filled() < count) {
          if (chunks.empty() || chunks.back()->count == Chunk::CAPACITY) {
            chunks.push_back(fresh());
          }
          Chunk &last = *chunks.back();
          last.count = static_cast<uint32_t>(std::min<size_t>(Chunk::CAPACITY, last.count + (count - filled())));
        }
        refill();
      }
      // Writes the indices to the places from place on, in the order of
      // the list as filled() counts.
      void copy(std::span<const uint32_t> indices, size_t place) noexcept {
        while (!indices.empty()) {
          Chunk &chunk = *chunks[place / Chunk::CAPACITY];
          const size_t offset = place % Chunk::CAPACITY;
          const size_t count = std::min(indices.size(), Chunk::CAPACITY - offset);
          std::ranges::copy(indices.first(count), chunk.indices + offset);
          indices = indices.subspan(count);
          place += count;
        }
      }

      // The indices of size, oldest first.
      void appendTo(std::vector<uint32_t> &out) const {
        const auto count = static_cast<size_t>(std::max<int64_t>(left.load(std::memory_order_acquire), 0));
        for (size_t i = 0; i < count; ++i) {
          out.insert(out.end(), chunks[i]->indices, chunks[i]->indices + chunks[i]->count);
        }
      }

      // How many indices are left to hand out, but those in the chunks of
      // the threads.
      [[nodiscard]] size_t size() const noexcept {
        const auto count = static_cast<size_t>(std::max<int64_t>(left.load(std::memory_order_acquire), 0));
        size_t indices = 0;
        for (size_t i = 0; i < count; ++i) {
          indices += chunks[i]->count;
        }
        return indices;
      }

    private:
      // fill and fillEnd for the last chunk as its count has it.
      void refill() noexcept {
        published = static_cast<int64_t>(chunks.size());
        last = chunks.empty() ? nullptr : chunks.back();
        fill = last != nullptr ? last->indices + last->count : nullptr;
        fillEnd = last != nullptr ? last->indices + Chunk::CAPACITY : nullptr;
      }

      // The last chunk is full: another one after it.
      SC_NOINLINE void extend() {
        if (last != nullptr) {
          last->count = Chunk::CAPACITY;
        }
        chunks.reserve(chunks.size() + 1);
        chunks.push_back(fresh());
        refill();
      }

      // An empty chunk: one a thread emptied, or else a new one.
      Chunk *fresh() {
        if (Chunk *const chunk = empty.load(std::memory_order_acquire)) {
          empty.store(chunk->next, std::memory_order_relaxed);
          chunk->count = 0;
          return chunk;
        }
        all.reserve(all.size() + 1);
        auto *const chunk = new Chunk;
        all.push_back(chunk);
        return chunk;
      }
    };

    // What an area has: where it looks for its next page, the indices
    // destroy gave back and the page of every thread.
    struct Area {
      explicit Area(uint32_t start) : cursor(start) {}

      // The page to look at first for the next one. Only changed under
      // m_pageMutex.
      uint32_t cursor;
      FreeList free;
      // The last one for the threads without one of their own, see withShare.
      std::array<Share, MAX_THREADS + 1> shares{};
    };

  public:
    // Which area the entities made without components and the rare ones go
    // to. The world numbers the areas of its sets of components from
    // FIRST_AREA on.
    static constexpr uint32_t COMMON_AREA = 0;
    static constexpr uint32_t RARE_AREA = 1;
    static constexpr uint32_t FIRST_AREA = 2;
    // A page knows its area in 16 bits, and 0 is for no area.
    static constexpr uint32_t AREA_LIMIT = 0xFFFF;

  private:
    // Where the tables lie in the range of the allocator, see m_reserved.
    // Each one a whole number of OS pages, so that each starts at one.
    static constexpr size_t BLOCKS_BYTES = BLOCK_COUNT * sizeof(std::atomic<uint32_t *>);
    static constexpr size_t OWNERS_BYTES = (size_t{1} << PAGE_NUMBER_BITS) * sizeof(std::atomic<uint16_t>);
    static constexpr size_t ORDER_BYTES = (size_t{1} << PAGE_NUMBER_BITS) * sizeof(uint32_t);
    static constexpr size_t AREAS_BYTES = size_t{AREA_LIMIT + 1} * sizeof(std::atomic<Area *>);
    static constexpr size_t OWNERS_AT = BLOCKS_BYTES;
    static constexpr size_t ORDER_AT = OWNERS_AT + OWNERS_BYTES;
    static constexpr size_t AREAS_AT = ORDER_AT + ORDER_BYTES;
    static constexpr size_t RESERVED_BYTES = AREAS_AT + AREAS_BYTES;
    static_assert(OWNERS_AT % memory::OS_PAGE_SIZE == 0 && ORDER_AT % memory::OS_PAGE_SIZE == 0 &&
                  AREAS_AT % memory::OS_PAGE_SIZE == 0);

  public:
    // The tables get memory with their first use, all zero: 7 MiB of
    // addresses in one range, of which most worlds touch a page or two of
    // each.
    //
    // With pageBits below PAGE_NUMBER_BITS only the first 2^pageBits pages
    // are handed out, for tests that use them all up; every area starts
    // where it would, scaled down to them.
    explicit EntityAllocator(unsigned pageBits = PAGE_NUMBER_BITS) :
        m_pageLimit(pageBits >= PAGE_NUMBER_BITS ? PAGE_COUNT : uint32_t{1} << pageBits),
        m_startShift(pageBits >= PAGE_NUMBER_BITS ? 0 : PAGE_NUMBER_BITS - pageBits),
        m_reserved(static_cast<std::byte *>(memory::reserve(RESERVED_BYTES))) {
      try {
        memory::commit(m_reserved, RESERVED_BYTES);
      } catch (...) {
        memory::release(m_reserved, RESERVED_BYTES);
        throw;
      }
      areaTable()[COMMON_AREA].store(&m_common, std::memory_order_relaxed);
      m_areaCount.store(COMMON_AREA + 1, std::memory_order_relaxed);
    }

    ~EntityAllocator() {
      // Only the blocks of pages handed out have memory, a block may have
      // several of them.
      const uint32_t pages = pageCount();
      for (uint32_t place = 0; place < pages; ++place) {
        ::operator delete(
            blocks()[pageAt(place) >> (BLOCK_BITS - PAGE_BITS)].exchange(nullptr, std::memory_order_relaxed),
            BLOCK_ALIGN);
      }
      const uint32_t areas = m_areaCount.load(std::memory_order_relaxed);
      // m_common is the allocator's own.
      for (uint32_t area = COMMON_AREA + 1; area < areas; ++area) {
        delete areaTable()[area].load(std::memory_order_relaxed);
      }
      memory::release(m_reserved, RESERVED_BYTES);
    }

    EntityAllocator(const EntityAllocator &) = delete;
    EntityAllocator &operator=(const EntityAllocator &) = delete;

    // An index of the area that was given back by destroy, or else the next
    // one of the calling thread there. Throws std::length_error if all pages
    // are taken, std::out_of_range for an area not below AREA_LIMIT.
    //
    // Inlined: in a loop of World::create of its own, Clang called this for
    // every entity (cost 345, threshold 250), and creating 100K entities with
    // 2 components and destroying them one by one took 32.9 instead of 29.7M
    // instructions, 2.03 instead of 1.83 ms, together with give and destroy
    // (perf_ecs_world create). Forced alone, 2.02 ms. GCC inlined all three:
    // 1.83 ms either way.
    [[nodiscard]] SC_FORCE_INLINE Entity create(uint32_t area) { return create(this->area(area), area); }

    // The same in COMMON_AREA, which the allocator holds itself: through the
    // table of areas, 1M creates took 8.4 instead of 7.7 ms. Inlined, see
    // World::create.
    [[nodiscard]] SC_FORCE_INLINE Entity create() { return create(m_common, COMMON_AREA); }

    // An entity for every place of the span, as create makes them. Calls the
    // function with every run of indices it handed out, as (first index,
    // count): what destroy gave back in the rows it lies in, the rest in rows
    // as long as the pages of the thread allow. For a thread outside the pool
    // the function is called under the lock of withShare. If the function
    // throws, every entity of the span is made all the same, the function is
    // not called again, and the exception is thrown on.
    //
    // The indices given back are taken all at once, and every row of them
    // goes to the function in one call: one by one, a column made every one
    // of them on its own (count, mask and summary per entity), 14.5 instead
    // of 1.3 ns per entity with two components for indices that destroy had
    // given back in a row (BM_CreateEntitiesInBulk of ecs_benchmark, gcc);
    // in rows 2.1 ns at 1024 entities and 6.3 at 262144.
    template<typename Function>
    void create(std::span<Entity> entities, uint32_t area, Function &&run) {
      create(entities, this->area(area), area, run);
    }

    template<typename Function>
    void create(std::span<Entity> entities, Function &&run) {
      create(entities, m_common, COMMON_AREA, run);
    }

    // An index among those of the rare entities.
    [[nodiscard]] Entity create(Rare) { return create(RARE_AREA); }

  private:
    // Inlined with withShare and the lambda, a new page out of line: with
    // all of it in one function Clang kept that out of line, and creating
    // 100K entities with 2 components and destroying them one by one took
    // 31.8 instead of 29.9M instructions (perf_ecs_world create; 29.3M with
    // the list of single indices before the chunks).
    [[nodiscard]] SC_FORCE_INLINE Entity create(Area &in, uint32_t area) {
      return withShare(in, [&](Share &share) SC_FORCE_INLINE_LAMBDA {
        if (share.left != 0 || in.free.take(share)) {
          const uint32_t index = share.chunk->indices[--share.left];
          if (share.left == 0) [[unlikely]] {
            in.free.recycle(std::exchange(share.chunk, nullptr));
          }
          return makeEntity(index, *generation(index));
        }
        if (share.next == share.end) [[unlikely]] {
          startPage(in, area, share);
        }
        // Never handed out before.
        return makeEntity(share.next++, 0);
      });
    }

    // The next page of the area for the share.
    SC_NOINLINE SC_COLD void startPage(Area &in, uint32_t area, Share &share) {
      share.next = makePage(in, area);
      share.end = share.next + PAGE_SIZE;
    }

    template<typename Function>
    void create(std::span<Entity> entities, Area &in, uint32_t area, Function &run) {
      // Once the function threw, the entities are made all the same, without
      // it, and the exception goes on afterwards: stopped there, the indices
      // taken from the free list after it were lost, and the new ones of the
      // run it threw in were handed out once more by the next create.
      std::exception_ptr failed;
      const auto give = [&](uint32_t first, uint32_t count) {
        if (failed) {
          return;
        }
        try {
          run(first, count);
        } catch (...) {
          failed = std::current_exception();
        }
      };
      size_t made = 0;
      // The indices given back first, from the back of each chunk, so that
      // those destroy gave back in a row keep their order. Taken from the
      // share under withShare, gone through outside of it: in its lambda,
      // with made and entities through references, creating 100K entities
      // with 2 components at once in a world emptied before took 255 instead
      // of 163 µs.
      while (made < entities.size()) {
        Chunk *emptied = nullptr;
        const std::span<const uint32_t> reused = withShare(in, [&](Share &share) -> std::span<const uint32_t> {
          if (share.left == 0 && !in.free.take(share)) {
            return {};
          }
          const auto taken = static_cast<uint32_t>(std::min<size_t>(entities.size() - made, share.left));
          share.left -= taken;
          const std::span<const uint32_t> part{share.chunk->indices + share.left, taken};
          if (share.left == 0) {
            emptied = std::exchange(share.chunk, nullptr);
          }
          return part;
        });
        if (reused.empty()) {
          break;
        }
        for (size_t i = 0; i < reused.size();) {
          const uint32_t first = reused[i];
          uint32_t count = 1;
          while (i + count < reused.size() && reused[i + count] == first + count) {
            ++count;
          }
          for (uint32_t k = 0; k < count; ++k) {
            entities[made + k] = makeEntity(first + k, *generation(first + k));
          }
          give(first, count);
          made += count;
          i += count;
        }
        if (emptied != nullptr) {
          in.free.recycle(emptied);
        }
      }

      withShare(in, [&](Share &share) {
        while (made < entities.size()) {
          if (share.next == share.end) {
            share.next = makePage(in, area);
            share.end = share.next + PAGE_SIZE;
          }
          const auto count = static_cast<uint32_t>(std::min<size_t>(entities.size() - made, share.end - share.next));
          for (uint32_t i = 0; i < count; ++i) {
            entities[made + i] = makeEntity(share.next + i, 0);
          }
          give(share.next, count);
          share.next += count;
          made += count;
        }
      });
      if (failed) {
        std::rethrow_exception(failed);
      }
    }

  public:
    // What destroy needs of an entity that exists, from find: its
    // generation and the owner of its page. Empty for one that does not.
    struct Living {
      uint32_t *generation = nullptr;
      uint16_t owner = 0;

      [[nodiscard]] explicit operator bool() const noexcept { return generation != nullptr; }
    };

    // valid, with what destroy needs: World::destroy looked up the owner and
    // the generation for valid and again for destroy, with the virtual calls
    // of the columns in between. Creating 100K entities with 2 components and
    // destroying them one by one took 29.33 instead of 29.73M instructions
    // and 1.82 instead of 1.88 ms (Clang, perf_ecs_world create).
    [[nodiscard]] SC_FORCE_INLINE Living find(Entity entity) const noexcept {
      const uint32_t index = indexOf(entity);
      // Also for an index from INDEX_LIMIT on: its page is never handed out.
      const uint16_t owner = owners()[index >> PAGE_BITS].load(std::memory_order_acquire);
      if (owner == 0) {
        return {};
      }
      uint32_t *const current = generation(index);
      if (current == nullptr || *current != generationOf(entity)) {
        return {};
      }
      return {.generation = current, .owner = owner};
    }

    [[nodiscard]] bool valid(Entity entity) const noexcept { return static_cast<bool>(find(entity)); }

    // The entity must exist. Its index is handed out again with another
    // generation, so that the entity stays invalid.
    //
    // Inlined with give: Clang called give for every entity, and this instead
    // once give alone was forced. The times are at create(area); give and
    // this forced without it took 1.87 ms.
    SC_FORCE_INLINE void destroy(Entity entity) {
      const uint32_t index = indexOf(entity);
      destroy({.generation = generation(index), .owner = owners()[index >> PAGE_BITS].load(std::memory_order_relaxed)},
              index);
    }

    // The same with what find gave for it.
    SC_FORCE_INLINE void destroy(Living living, uint32_t index) {
      assert(living);
      ++*living.generation;
      // Back to where it came from.
      areaTable()[living.owner - 1].load(std::memory_order_relaxed)->free.give(index);
    }

    // destroy for every entity that exists: one given twice or no longer
    // there is left out. Calls the function with the index of each one it
    // destroys and returns how many those were. The indices go back to their
    // lists in one step each.
    //
    // Inlined into the caller, so that the function is one of its locals:
    // called with it from World::destroyQuietly, Clang kept the pointer to it
    // on the stack and loaded the world through it again for every entity.
    // Creating 100K entities with 2 components at once and destroying them
    // at once took 2.23 instead of 2.77M cycles (535 instead of 658 µs); GCC
    // inlined it: 2.06M either way.
    template<typename Function>
    SC_FORCE_INLINE size_t destroyMany(std::span<const Entity> entities, Function &&function) {
      openAll();
      size_t destroyed = 0;
      LastList last;
      for (const Entity entity: entities) {
        if (!valid(entity)) {
          continue;
        }
        const uint32_t index = indexOf(entity);
        ++*generation(index);
        listOf(index, last).add(index);
        function(index);
        ++destroyed;
      }
      closeAll();
      return destroyed;
    }

    // How many entities exist: every index of the pages handed out to the
    // threads, less those the threads have not handed out yet and those
    // destroy gave back, in the lists and in the chunks of the threads. Worked out, not counted by create and destroy:
    // a count would be one more locked instruction per create, on a cache line that every creating thread writes. Reads
    // the Share of every thread in every area, 129 cache lines each. Nothing may create or destroy next to it, as next
    // to destroy: the shares are the threads' own and read without a lock.
    [[nodiscard]] size_t alive() const noexcept {
      if (m_mirrors) {
        return m_mirroredAlive;
      }
      size_t count = size_t{pageCount()} << PAGE_BITS;
      const uint32_t areas = m_areaCount.load(std::memory_order_acquire);
      for (uint32_t area = 0; area < areas; ++area) {
        const Area *const in = areaTable()[area].load(std::memory_order_acquire);
        if (in == nullptr) {
          continue;
        }
        for (const Share &share: in->shares) {
          count -= size_t{share.end - share.next} + share.left;
        }
        count -= in->free.size();
      }
      return count;
    }

    // Writes down what the allocator knows, into the vectors of a state used
    // before if it is given one. What threads hold and have not handed out,
    // of a chunk or of a page, counts as free: the threads of a later run are
    // others. Afterwards alive of a restored allocator is alive of this one.
    // Nothing may create or destroy next to it, as next to alive.
    void save(AllocatorState &state) const {
      const uint32_t pages = pageCount();
      const uint32_t areas = m_areaCount.load(std::memory_order_acquire);
      state.pages.resize(pages);
      state.owners.resize(pages);
      state.generations.resize(size_t{pages} * PAGE_SIZE);
      std::vector<bool> owning(areas, false);
      for (uint32_t place = 0; place < pages; ++place) {
        const uint32_t page = pageAt(place);
        const uint32_t area = areaNumberOf(page << PAGE_BITS);
        state.pages[place] = page;
        state.owners[place] = static_cast<uint16_t>(area);
        owning[area] = true;
        std::copy_n(generation(page << PAGE_BITS), PAGE_SIZE, state.generations.data() + (size_t{place} * PAGE_SIZE));
      }
      size_t kept = 0;
      for (uint32_t number = 0; number < areas; ++number) {
        if (!owning[number]) {
          continue;
        }
        if (kept == state.areas.size()) {
          state.areas.emplace_back();
        }
        AllocatorState::Area &out = state.areas[kept++];
        const Area &in = *areaTable()[number].load(std::memory_order_acquire);
        out.number = number;
        out.cursor = in.cursor;
        out.free.clear();
        in.free.appendTo(out.free);
        for (const Share &share: in.shares) {
          if (share.left != 0) {
            out.free.insert(out.free.end(), share.chunk->indices, share.chunk->indices + share.left);
          }
          for (uint32_t index = share.next; index != share.end; ++index) {
            out.free.push_back(index);
          }
        }
      }
      state.areas.resize(kept);
    }

    // Takes on a state in an allocator that has handed out nothing yet, which
    // std::logic_error says otherwise. A state may come out of a file: false
    // for one no allocator can have written (see restorable), with the
    // allocator as it was. What it costs stays in proportion to the state: an
    // area must own a page, so that a small state cannot ask for many of them.
    [[nodiscard]] bool restore(const AllocatorState &state) {
      if (pageCount() != 0 || m_areaCount.load(std::memory_order_relaxed) != COMMON_AREA + 1) {
        throw std::logic_error("sc::ecs: restore into an allocator that was used");
      }
      if (!restorable(state)) {
        return false;
      }
      for (const AllocatorState::Area &from: state.areas) {
        Area &into = area(from.number);
        into.cursor = from.cursor;
        into.free.open();
        for (const uint32_t index: from.free) {
          into.free.add(index);
        }
        into.free.close();
      }
      const std::scoped_lock lock{m_pageMutex};
      for (size_t place = 0; place < state.pages.size(); ++place) {
        const uint32_t page = state.pages[place];
        const uint32_t first = page << PAGE_BITS;
        makeBlock(first);
        std::copy_n(state.generations.data() + (place * PAGE_SIZE), PAGE_SIZE, generation(first));
        order()[place] = page;
        owners()[page].store(static_cast<uint16_t>(state.owners[place] + 1), std::memory_order_release);
      }
      m_pageCount.store(static_cast<uint32_t>(state.pages.size()), std::memory_order_release);
      return true;
    }

    // Takes on the pages of another allocator, in the same order, for an allocator
    // that only mirrors it and makes no entity. False if it made one of its own, or
    // mirrored another: its pages are not the start of those. No free indices come
    // along, alive gives what the other one had. mirrorGeneration then takes on the
    // generations of every page.
    [[nodiscard]] bool mirrorPages(const EntityAllocator &from) {
      const uint32_t have = pageCount();
      const uint32_t pages = from.pageCount();
      if (have > pages || !std::equal(order(), order() + have, from.order())) {
        return false;
      }
      const std::scoped_lock lock{m_pageMutex};
      for (uint32_t place = have; place < pages; ++place) {
        const uint32_t page = from.order()[place];
        makeBlock(page << PAGE_BITS);
        order()[place] = page;
        owners()[page].store(from.owners()[page].load(std::memory_order_relaxed), std::memory_order_release);
      }
      m_pageCount.store(pages, std::memory_order_release);
      m_mirrors = true;
      m_mirroredAlive = from.alive();
      return true;
    }

    // Fetches the memory of the generations of a page for mirrorPages, which does
    // not take the page on here: an allocator that has it, or made it itself, stays
    // as it is. Nothing else may run on the allocator next to it.
    void warmMirror(uint32_t page) {
      const std::scoped_lock lock{m_pageMutex};
      if (owners()[page].load(std::memory_order_relaxed) != 0) {
        return;
      }
      const uint32_t first = page << PAGE_BITS;
      makeBlock(first);
      auto *const bytes = reinterpret_cast<std::byte *>(generation(first));
      for (size_t at = 0; at < PAGE_SIZE * sizeof(uint32_t); at += memory::OS_PAGE_SIZE) {
        // Volatile: nothing reads the generations of a page not handed out.
        *reinterpret_cast<volatile std::byte *>(bytes + at) = std::byte{0};
      }
    }

    // Other threads may do other pages.
    void mirrorGeneration(const EntityAllocator &from, uint32_t place) noexcept {
      const uint32_t first = order()[place] << PAGE_BITS;
      std::copy_n(from.generation(first), PAGE_SIZE, generation(first));
    }

    // destroyMany in two halves, for threads that take a page of entities
    // each: kill ends the entity if it exists, without giving its index back,
    // which giveMany does afterwards for all of them on one thread. kill only
    // touches the generation of the index, so threads may kill entities of
    // different pages at the same time, but nothing else may run.
    // Not const though tidy finds it could be: it ends the entity, only
    // through the pointer generation() hands out.
    [[nodiscard]] bool kill(Entity entity) noexcept { // NOLINT(readability-make-member-function-const)
      if (!valid(entity)) {
        return false;
      }
      ++*generation(indexOf(entity));
      return true;
    }

    // The indices of entities kill ended, to the lists they came from in one
    // step each. Must have nothing running next to it.
    void giveMany(std::span<const uint32_t> indices) {
      openAll();
      LastList last;
      for (const uint32_t index: indices) {
        listOf(index, last).add(index);
      }
      closeAll();
    }

    // giveMany for the indices of many pages, each span those of one page,
    // on the calling thread and the pool: the lists get their final size
    // first, and every page is copied to its place by one thread. On one
    // thread giving 1M indices back took about 0.93 ms, a third of
    // World::parallelDestroy. The indices of a page all belong to its area,
    // so a page goes to one list in one piece.
    void giveMany(std::span<const std::span<const uint32_t>> pages, size_t helpers) {
      openAll();
      const uint32_t areas = m_areaCount.load(std::memory_order_relaxed);
      m_fills.resize(areas);
      for (uint32_t area = 0; area < areas; ++area) {
        const Area *const in = areaTable()[area].load(std::memory_order_relaxed);
        m_fills[area] = in != nullptr ? in->free.filled() : 0;
      }
      m_places.resize(pages.size());
      for (size_t i = 0; i < pages.size(); ++i) {
        if (pages[i].empty()) {
          continue;
        }
        size_t &at = m_fills[areaNumberOf(pages[i].front())];
        m_places[i] = at;
        at += pages[i].size();
      }
      for (uint32_t area = 0; area < areas; ++area) {
        if (Area *const in = areaTable()[area].load(std::memory_order_relaxed)) {
          in->free.grow(m_fills[area]);
        }
      }
      threading::parallelFor(pages.size(), 1, helpers, [&](size_t first, size_t last) {
        for (size_t i = first; i < last; ++i) {
          if (!pages[i].empty()) {
            FreeList &list = areaOf(pages[i].front()).free;
            list.copy(pages[i], m_places[i]);
          }
        }
      });
      closeAll();
    }

    // How many pages were handed out to threads, and the number of each, in
    // the order they were handed out: a row that a loop can go through and
    // split up between threads. A page stays in it for good.
    [[nodiscard]] uint32_t pageCount() const noexcept { return m_pageCount.load(std::memory_order_acquire); }
    [[nodiscard]] uint32_t pageAt(uint32_t place) const noexcept { return order()[place]; }

    // The area of a page that was handed out.
    [[nodiscard]] uint32_t areaNumberOf(uint32_t index) const noexcept {
      return uint32_t{owners()[index >> PAGE_BITS].load(std::memory_order_relaxed)} - 1;
    }

    // The page area k starts at: k with its PAGE_NUMBER_BITS bits in reverse
    // order, past the last page that may be handed out at 0 again.
    [[nodiscard]] static constexpr uint32_t startOf(uint32_t area) noexcept {
      uint32_t page = 0;
      for (unsigned bit = 0; bit < PAGE_NUMBER_BITS; ++bit) {
        page |= ((area >> bit) & 1u) << (PAGE_NUMBER_BITS - 1 - bit);
      }
      return page < PAGE_COUNT ? page : 0;
    }

    // The generation of an index, followed by those of the indices after it up
    // to the end of their page. Null if no entity ever had an index near it.
    [[nodiscard]] uint32_t *generation(uint32_t index) const noexcept {
      uint32_t *block = blocks()[index >> BLOCK_BITS].load(std::memory_order_acquire);
      return block != nullptr ? block + (index & (BLOCK_SIZE - 1)) : nullptr;
    }

  private:
    // Whether a state fits this allocator and holds together: the sizes agree,
    // pages and free indices are there once each, an area is there once and
    // owns a page, a page belongs to an area that is there, and a free index
    // lies in a page of its area.
    [[nodiscard]] bool restorable(const AllocatorState &state) const {
      if (state.pages.size() > m_pageLimit || state.owners.size() != state.pages.size() ||
          state.generations.size() != state.pages.size() * PAGE_SIZE) {
        return false;
      }
      // First: the search for the area of a page needs them sorted.
      size_t freeCount = 0;
      for (size_t i = 0; i < state.areas.size(); ++i) {
        const AllocatorState::Area &area = state.areas[i];
        if (area.number >= AREA_LIMIT || (i != 0 && area.number <= state.areas[i - 1].number) ||
            area.cursor >= m_pageLimit || area.free.size() > state.pages.size() * PAGE_SIZE) {
          return false;
        }
        freeCount += area.free.size();
      }
      if (freeCount > state.pages.size() * PAGE_SIZE) {
        return false;
      }
      std::vector<std::pair<uint32_t, uint16_t>> pages(state.pages.size());
      for (size_t place = 0; place < pages.size(); ++place) {
        if (state.pages[place] >= m_pageLimit) {
          return false;
        }
        pages[place] = {state.pages[place], state.owners[place]};
      }
      std::ranges::sort(pages);
      if (std::ranges::adjacent_find(pages, {}, [](const auto &page) { return page.first; }) != pages.end()) {
        return false;
      }
      // Whether an area owns a page, at its place in the areas.
      std::vector<bool> owning(state.areas.size(), false);
      for (const auto &[page, owner]: pages) {
        const auto found = std::ranges::lower_bound(state.areas, uint32_t{owner}, {}, &AllocatorState::Area::number);
        if (found == state.areas.end() || found->number != owner) {
          return false;
        }
        owning[static_cast<size_t>(found - state.areas.begin())] = true;
      }
      if (!std::ranges::all_of(owning, [](bool owns) { return owns; })) {
        return false;
      }
      // A bit per slot of the pages finds an index twice. Sorting them made a load
      // of 5M entities with every second one free take 168 instead of 23 ms: their
      // order sent the sort to its heapsort.
      constexpr size_t PAGE_WORD_COUNT = PAGE_SIZE / 64;
      std::vector<uint64_t> seen(pages.size() * PAGE_WORD_COUNT, 0);
      for (const AllocatorState::Area &area: state.areas) {
        // The indices of a page mostly come together: one search for each of
        // them would be the most of this.
        uint32_t lastPage = ~uint32_t{0};
        uint64_t *words = nullptr;
        for (const uint32_t index: area.free) {
          const uint32_t page = index >> PAGE_BITS;
          if (page != lastPage) {
            const auto found = std::ranges::lower_bound(pages, page, {}, [](const auto &each) { return each.first; });
            if (found == pages.end() || found->first != page || found->second != area.number) {
              return false;
            }
            lastPage = page;
            words = seen.data() + (static_cast<size_t>(found - pages.begin()) * PAGE_WORD_COUNT);
          }
          const uint32_t slot = index & (PAGE_SIZE - 1);
          const uint64_t bit = uint64_t{1} << (slot % 64);
          if ((words[slot / 64] & bit) != 0) {
            return false;
          }
          words[slot / 64] |= bit;
        }
      }
      return true;
    }

    [[nodiscard]] std::atomic<uint32_t *> *blocks() const noexcept {
      return reinterpret_cast<std::atomic<uint32_t *> *>(m_reserved);
    }
    [[nodiscard]] std::atomic<uint16_t> *owners() const noexcept {
      return reinterpret_cast<std::atomic<uint16_t> *>(m_reserved + OWNERS_AT);
    }
    [[nodiscard]] uint32_t *order() const noexcept { return reinterpret_cast<uint32_t *>(m_reserved + ORDER_AT); }
    [[nodiscard]] std::atomic<Area *> *areaTable() const noexcept {
      return reinterpret_cast<std::atomic<Area *> *>(m_reserved + AREAS_AT);
    }

    // The area with the number, made if it is not there yet.
    [[nodiscard]] Area &area(uint32_t number) {
      if (number >= AREA_LIMIT) [[unlikely]] {
        throw std::out_of_range("sc::ecs: area beyond EntityAllocator::AREA_LIMIT");
      }
      if (Area *const found = areaTable()[number].load(std::memory_order_acquire)) [[likely]] {
        return *found;
      }
      return makeArea(number);
    }

    // The area of an index that was handed out.
    [[nodiscard]] Area &areaOf(uint32_t index) const noexcept {
      return *areaTable()[areaNumberOf(index)].load(std::memory_order_relaxed);
    }

    // The free list of the page an index lies in, remembered for the next
    // index of the same page: the indices of a page mostly come one after the
    // other. Looking up the area of every index (its owner, then the table of
    // areas, then the list), World::destroy(span) of 100 000 entities with two
    // components took 1 020 instead of 785 µs.
    struct LastList {
      uint32_t page = ~uint32_t{0};
      FreeList *list = nullptr;
    };
    [[nodiscard]] FreeList &listOf(uint32_t index, LastList &last) const noexcept {
      if (index >> PAGE_BITS != last.page) [[unlikely]] {
        last.page = index >> PAGE_BITS;
        last.list = &areaOf(index).free;
      }
      return *last.list;
    }

    // The rest of area, for its first entity. Out of line, it is done once.
    [[gnu::noinline, gnu::cold]] Area &makeArea(uint32_t number) {
      const std::scoped_lock lock{m_pageMutex};
      std::atomic<Area *> &slot = areaTable()[number];
      if (Area *const found = slot.load(std::memory_order_relaxed)) {
        return *found;
      }
      auto *const made = new Area{startOf(number) >> m_startShift};
      slot.store(made, std::memory_order_release);
      if (m_areaCount.load(std::memory_order_relaxed) <= number) {
        m_areaCount.store(number + 1, std::memory_order_release);
      }
      return *made;
    }

    // open and close of the lists of all areas, see FreeList.
    void openAll() {
      const uint32_t areas = m_areaCount.load(std::memory_order_relaxed);
      for (uint32_t area = 0; area < areas; ++area) {
        if (Area *const in = areaTable()[area].load(std::memory_order_relaxed)) {
          in->free.open();
        }
      }
    }
    void closeAll() {
      const uint32_t areas = m_areaCount.load(std::memory_order_relaxed);
      for (uint32_t area = 0; area < areas; ++area) {
        if (Area *const in = areaTable()[area].load(std::memory_order_relaxed)) {
          in->free.close();
        }
      }
    }

    // Calls the function with the Share of the calling thread in the area.
    // The threads without one of their own, those outside the pool
    // (threading::NO_THREAD_ID) and pool threads beyond MAX_THREADS, use one
    // together, one at a time.
    template<typename Function>
    SC_FORCE_INLINE std::invoke_result_t<Function &, Share &> withShare(Area &area, Function &&function) {
      const uint32_t thread = threading::threadId();
      if (thread < MAX_THREADS) [[likely]] {
        return function(area.shares[thread]);
      }
      const std::scoped_lock lock{m_sharedMutex};
      return function(area.shares[MAX_THREADS]);
    }

    // The first index of a page no thread has indices of yet, for the area:
    // the first free one from its cursor on, past the last page at 0 again.
    // Throws std::length_error if there is none.
    // Under a lock: a page is handed out once per PAGE_SIZE entities, and the
    // row of pages must not get a gap that a loop would find.
    uint32_t makePage(Area &area, uint32_t number) {
      const std::scoped_lock lock{m_pageMutex};
      uint32_t page = area.cursor;
      for (uint32_t tried = 0; tried < m_pageLimit; ++tried) {
        if (owners()[page].load(std::memory_order_relaxed) == 0) {
          const uint32_t first = page << PAGE_BITS;
          makeBlock(first);
          // Zeroed here instead of with the whole block: a block fresh from
          // the OS got its memory in the first destroy of each index, by a
          // read (the zero page) and then a write, two faults per 4 KiB; now
          // one, in create. 100K created and then destroyed all at once, µs
          // create + destroy, block fresh from the OS: 245 + 763 before,
          // 386 + 510 now; block reused from the allocator: 428 + 461
          // before, 318 + 410 now (mi_zalloc zeroed all 256 KiB at once).
          std::memset(generation(first), 0, PAGE_SIZE * sizeof(uint32_t));
          area.cursor = page + 1 < m_pageLimit ? page + 1 : 0;
          const uint32_t place = m_pageCount.load(std::memory_order_relaxed);
          order()[place] = page;
          // After the generations: valid finds the page handed out only once
          // they are there.
          owners()[page].store(static_cast<uint16_t>(number + 1), std::memory_order_release);
          m_pageCount.store(place + 1, std::memory_order_release);
          return first;
        }
        page = page + 1 < m_pageLimit ? page + 1 : 0;
      }
      throw std::length_error("sc::ecs: no entity index is left");
    }

    // Makes sure the generations of the index and its page have memory, not
    // zeroed: makePage zeroes those of a page before it hands it out, and
    // nothing reads the generations of a page not handed out.
    void makeBlock(uint32_t index) {
      std::atomic<uint32_t *> &slot = blocks()[index >> BLOCK_BITS];
      if (slot.load(std::memory_order_acquire) != nullptr) [[likely]] {
        return;
      }
      // Only under m_pageMutex, so no other thread makes it meanwhile.
      slot.store(static_cast<uint32_t *>(::operator new(BLOCK_SIZE * sizeof(uint32_t), BLOCK_ALIGN)),
                 std::memory_order_release);
    }

    // The tables, at the offsets above: the generations of every index
    // block, null until an index of it is handed out; the area of every page
    // plus one, 0 for one not handed out; the pages in the order they were
    // handed out; and every area, null until it is used.
    // How many pages are handed out at most, and how far the start of an
    // area is shifted down for that, see the constructor.
    uint32_t m_pageLimit;
    unsigned m_startShift;
    // See mirrorPages.
    bool m_mirrors = false;
    size_t m_mirroredAlive = 0;
    std::byte *m_reserved;
    Area m_common{startOf(COMMON_AREA)};
    alignas(64) std::atomic<uint32_t> m_pageCount{0};
    std::atomic<uint32_t> m_areaCount{0};
    // Held while a page or an area is made.
    std::mutex m_pageMutex;
    // For the threads that have no Share of their own, see withShare.
    std::mutex m_sharedMutex;
    // Where the indices of every page go in giveMany of pages, and how far
    // the list of every area is filled meanwhile.
    std::vector<size_t> m_places;
    std::vector<size_t> m_fills;
  };

} // namespace sc::ecs::internal
