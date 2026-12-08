#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "sc/hash/hash.hpp"
#include "sc/io/atomic_file.hpp"
#include "sc/io/codec.hpp"
#include "sc/threading/background.hpp"
#include "sc/threading/threading.hpp"

#include "inherit.hpp"
#include "relation.hpp"
#include "resource.hpp"
#include "world.hpp"

// Saved worlds. Nothing in a world ever moves, so an entity handle inside a
// component stays right as long as the indices and generations come along, and
// nothing has to be rewritten.
//
//   SaveSchema schema;
//   schema.bytes<Position>("game/position", 1);
//   schema.skip<Particle>();
//   schema.skipEntitiesWith<Temporary>();
//   schema.global<GameTime>("game/time", 1);
//   schema.skipGlobal<Input>();
//   schema.set<Position, Velocity>("game/moving");
//   schema.block("game/scripts", 3, writeScripts, readScripts);   // what is not in the world
//
//   WorldSaver saver{schema, sc::io::defaultCodec()};
//   if (saver.snapshot(world)) {                 // at a schedule point: all that blocks
//     auto task = saver.write("slot1.sav");      // on the background lane, the game goes on
//   }
//
//   saver.saveNow(world, "slot1.sav");           // at the end of the game: all threads, no copy
//
//   files.read("slot1.sav", [&](sc::io::FileResult file) {   // through sc::io::FileReader
//     World loaded;
//     auto done = loadWorld(loaded, schema, file->bytes());
//   });
//
// Components that are not just bytes take a writer and a reader, see
// SaveSchema::custom; saveRelation does that for relate.
//
// A save is little-endian, and the checksums are rapidhash: another version of
// it needs another FORMAT_VERSION.
static_assert(std::endian::native == std::endian::little, "sc::ecs: a save holds components as they are in memory");

namespace sc::ecs::internal {

  template<typename T>
  class TypedColumn;

  template<typename T>
  class TypedGlobal;

  struct BlockAccess;

} // namespace sc::ecs::internal

namespace sc::ecs {

  class WorldSaver;

  // Why loadWorld gave up. The world is to be thrown away then: it may be
  // filled in part.
  enum class LoadError : uint8_t {
    // Does not start like a save.
    NotASave,
    // A save of another format, or of a build with other limits of the indices.
    WrongFormat,
    // Damaged: cut off, a checksum that does not fit, or numbers that do not
    // go together.
    Damaged,
    // A block of a codec that loadWorld was not given.
    UnknownCodec,
    // A component the schema does not name; SaveSchema::dropOnLoad says that
    // it is to be left out.
    UnknownComponent,
    // A component of another version or size than the schema has.
    ComponentMismatch,
    OutOfMemory,
    // The file could not be opened or read: readSaveBlock of a path.
    CannotRead,
  };

  // Why loadWorld gave up, and of what, if it was one thing.
  struct LoadFailure {
    LoadFailure(LoadError why, std::string of = {}) : error(why), name(std::move(of)) {} // NOLINT(*-explicit-*)

    friend bool operator==(const LoadFailure &failure, LoadError error) noexcept { return failure.error == error; }

    LoadError error;
    // The name in the schema or in the save of the component or global value:
    // with UnknownComponent and ComponentMismatch always, with Damaged if a
    // read or migrate function found it.
    std::string name;
    // Of a ComponentMismatch for a layout, what the save says and what was looked for:
    // the first is for Rules::acceptHash. 0 for all else.
    uint64_t savedHash = 0;
    uint64_t expectedHash = 0;
    // What differs, member by member, if the save says what it held: for a person.
    std::string detail;
    // Of a read function that went wrong: the index of the entity whose component
    // it was reading (indexOf), and how many bytes of its section it left unread,
    // 0 if it read too far or threw. NO_INDEX for all else.
    static constexpr uint32_t NO_INDEX = ~uint32_t{0};
    uint32_t index = NO_INDEX;
    uint64_t unread = 0;
  };

  // Says what a type reflect cannot look into is made of, for one in a library with
  // constructors, as a vector of a math library. Without it reflect only sees its size.
  //
  //   template<> struct sc::ecs::ReflectedMembers<glm::vec3> {
  //     static constexpr std::tuple MEMBERS{&glm::vec3::x, &glm::vec3::y, &glm::vec3::z};
  //   };
  template<typename T>
  struct ReflectedMembers;

  // True says of such a type that reflect is to see only its size, without the warning
  // that it does otherwise: for one whose members do not matter here.
  //
  //   template<> inline constexpr bool sc::ecs::reflectOnlySize<Handle> = true;
  template<typename T>
  inline constexpr bool reflectOnlySize = false;

  // What a load that worked found out of step between save and schema, for a game
  // to log or show: no error, as a block may be somebody else's or from before. A
  // name spelt wrong shows up in both lists.
  struct LoadReport {
    // Blocks of the save that the schema does not name or drop, passed over.
    std::vector<std::string> unusedBlocks;
    // Blocks the schema reads and the save has not: their read was not called.
    std::vector<std::string> missingBlocks;
  };

  // What the write function of SaveSchema::custom writes a component to.
  class SaveWriter {
  public:
    template<typename T>
    void put(const T &value) {
      static_assert(std::is_trivially_copyable_v<T>, "sc::ecs: put writes bytes; write the members of anything else");
      putBytes({reinterpret_cast<const std::byte *>(&value), sizeof(T)});
    }

    void putBytes(std::span<const std::byte> bytes) { m_out.insert(m_out.end(), bytes.begin(), bytes.end()); }

    // With its size, for SaveReader::getString.
    void putString(std::string_view text) {
      put<uint64_t>(text.size());
      putBytes(std::as_bytes(std::span{text}));
    }

    // Entities of which those that the save leaves out are taken out on the
    // way, which is only known after the write function ran. A single handle
    // needs none of this: it is just invalid after loading.
    void putEntities(std::span<const Entity> entities) {
      m_lists.push_back(m_out.size());
      put<uint64_t>(entities.size());
      putBytes(std::as_bytes(entities));
    }

  private:
    friend class WorldSaver;
    template<typename T>
    friend class internal::TypedColumn;
    template<typename T>
    friend class internal::TypedGlobal;

    SaveWriter(std::vector<std::byte> &out, std::vector<uint64_t> &lists) : m_out(out), m_lists(lists) {}

    std::vector<std::byte> &m_out;
    std::vector<uint64_t> &m_lists;
  };

  // What the read function of SaveSchema::custom reads a component from, which
  // is input from outside: the section of this one component, whose size the save
  // holds. It has to take all of it. Past its end it says failed and gives empty
  // values, whatever follows in the file, and bytes it leaves unread are damage
  // as well: LoadFailure says of which entity. One component among thousands that
  // writer and reader see differently is found that way, and does not shift all
  // that follows. A read function need not check after every step, but must not
  // trust a size it read without asking for that many bytes first, as getBytes,
  // getString and getEntities do. What it means to pass over, it says with skip.
  class SaveReader {
  public:
    template<typename T>
    [[nodiscard]] T get() noexcept {
      static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>);
      T value{};
      if (m_left.size() < sizeof(T)) {
        fail();
        return value;
      }
      std::memcpy(&value, m_left.data(), sizeof(T));
      m_left = m_left.subspan(sizeof(T));
      return value;
    }

    [[nodiscard]] std::span<const std::byte> getBytes(uint64_t size) noexcept {
      if (size > m_left.size()) {
        fail();
        return {};
      }
      const std::span<const std::byte> bytes = m_left.first(static_cast<size_t>(size));
      m_left = m_left.subspan(static_cast<size_t>(size));
      return bytes;
    }

    [[nodiscard]] std::string getString() {
      const std::span<const std::byte> bytes = getBytes(get<uint64_t>());
      return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
    }

    [[nodiscard]] std::vector<Entity> getEntities() {
      const auto count = get<uint64_t>();
      if (count > m_left.size() / sizeof(Entity)) {
        fail();
        return {};
      }
      std::vector<Entity> entities(static_cast<size_t>(count));
      const std::span<const std::byte> bytes = getBytes(count * sizeof(Entity));
      if (!bytes.empty()) {
        std::memcpy(entities.data(), bytes.data(), bytes.size());
      }
      return entities;
    }

    // Passes over so many bytes on purpose; past the end as getBytes.
    void skip(uint64_t size) noexcept { static_cast<void>(getBytes(size)); }

    // How many bytes of the section are still to be read.
    [[nodiscard]] size_t left() const noexcept { return m_left.size(); }

    // The version the component was saved with, for reading older layouts.
    [[nodiscard]] uint32_t version() const noexcept { return m_version; }
    [[nodiscard]] bool failed() const noexcept { return m_failed; }

  private:
    template<typename T>
    friend class internal::TypedColumn;
    template<typename T>
    friend class internal::TypedGlobal;

    friend struct internal::BlockAccess;

    SaveReader(std::span<const std::byte> bytes, uint32_t version) noexcept : m_left(bytes), m_version(version) {}

    void fail() noexcept {
      m_failed = true;
      m_left = {};
    }

    std::span<const std::byte> m_left;
    uint32_t m_version;
    bool m_failed = false;
  };

} // namespace sc::ecs

namespace sc::ecs::internal {

  using PageMask = std::array<uint64_t, internal::PAGE_WORDS>;

  // Where the components of a custom frame went wrong: a slot of the page, or
  // PAGE_SIZE if it was the frame itself, and the bytes left unread.
  struct ReadFailure {
    uint32_t slot;
    uint64_t unread;
  };

  inline constexpr uint64_t SAVE_MAGIC = 0x3130564153435343; // "CSCSAV01" in memory
  // Frozen: whatever changes the bytes of a save needs a new number and a way to
  // read the old ones. tests/ecs/save_golden.inc is a save that has to keep
  // loading. A longer header, flags of its upper bits, a new block or a meta
  // section that need not be understood need no new number.
  inline constexpr uint32_t FORMAT_VERSION = 1;
  // The meta block is a row of sections: id, flags, size, what it holds. One this
  // build does not know is passed over, unless SECTION_REQUIRED says that the save
  // cannot be loaded right without it: then it is LoadError::WrongFormat.
  inline constexpr uint32_t SECTION_ALLOCATOR = 1;
  inline constexpr uint32_t SECTION_TABLE = 2;
  inline constexpr uint32_t SECTION_FRAMES = 3;
  inline constexpr uint32_t SECTION_GLOBALS = 4;
  inline constexpr uint32_t SECTION_SETS = 5;
  // What global values saved as bytes look like, by name, see SaveSchema::global.
  // Not required: a build that does not know it checks less and loads the same.
  inline constexpr uint32_t SECTION_GLOBAL_LAYOUTS = 6;
  // What components and global values of reflect look like, member by member: only
  // to say what differs when a hash does not fit. Not required either.
  inline constexpr uint32_t SECTION_LAYOUT_MEMBERS = 7;
  inline constexpr uint32_t SECTION_REQUIRED = 1;
  inline constexpr size_t SECTION_COUNT = 7;
  // What a save may hold apart from components at most: no state of an
  // allocator comes near it, and a larger number is damage.
  inline constexpr uint64_t MAX_META_BYTES = uint64_t{64} << 30;
  inline constexpr uint8_t FRAME_FULL = 1;
  // What a component is in the table of a save.
  inline constexpr uint32_t KIND_BYTES = 0;
  inline constexpr uint32_t KIND_CUSTOM = 1;
  // What a frame of a custom component may unpack to at most: a larger number
  // is damage.
  inline constexpr uint64_t MAX_CUSTOM_FRAME_BYTES = uint64_t{1} << 32;

  // In front of everything else. A later build may make it longer, for what it
  // wants to know before loading, without a new FORMAT_VERSION: what stands here
  // stays at its place, the frames start at headerBytes, and whoever knows nothing
  // of the rest passes over it. Its first three fields stay for good, whatever
  // FORMAT_VERSION comes.
  struct SaveHeader {
    uint64_t magic;
    // Of all from headerBytes up to the end of the header, known or not.
    uint64_t headerHash;
    uint64_t headerBytes;
    // None yet. A later build sets them, without a new FORMAT_VERSION: one of the
    // lower 32 bits this build does not know makes the save WrongFormat, for what
    // it could not load right; those of the upper 32 bits it passes over.
    uint64_t flags;
    uint32_t format;
    uint32_t metaCodec;
    uint32_t indexBits;
    uint32_t pageBits;
    uint64_t metaOffset;
    uint64_t metaPacked;
    uint64_t metaRaw;
    uint64_t metaHash;
    uint64_t fileBytes;
    // The blocks of SaveSchema::block lie here, between the frames and the meta
    // block, which ends the file; to be found with only the header at hand.
    uint64_t blocksOffset;
    uint64_t blocksBytes;
  };
  static_assert(sizeof(SaveHeader) == 104 && std::has_unique_object_representations_v<SaveHeader>);

  // In front of a block, its name right behind. A damaged one ends the way to
  // those behind it, so it has a checksum of its own, apart from the one of what
  // the block holds: a damaged block harms only whoever reads that one.
  struct BlockHead {
    // Of all from nameBytes up to the end of the name.
    uint64_t headHash;
    uint64_t nameBytes;
    uint64_t packed;
    uint64_t raw;
    uint64_t hash;
    uint32_t version;
    uint32_t codec;
  };
  static_assert(sizeof(BlockHead) == 48 && std::has_unique_object_representations_v<BlockHead>);

  inline constexpr uint64_t KNOWN_REQUIRED_FLAGS = 0;
  inline constexpr uint64_t REQUIRED_FLAGS_MASK = 0xffff'ffff;

  // Where SaveHeader::headerHash starts counting.
  inline constexpr size_t HEADER_HASHED_FROM = offsetof(SaveHeader, headerBytes);
  inline constexpr size_t BLOCK_HASHED_FROM = offsetof(BlockHead, nameBytes);
  // What a block may unpack to at most: a larger number is damage.
  inline constexpr uint64_t MAX_BLOCK_BYTES = uint64_t{64} << 30;

  // A save loadWorld would call damaged is not to be written: better a failed save, and
  // the old file still there, than a file that looks well until it is loaded.
  inline void checkSavedBytes(uint64_t bytes, uint64_t limit, const char *what) {
    if (bytes > limit) {
      throw std::length_error(std::string{"sc::ecs: more than a save can hold of "} + what);
    }
  }

  [[nodiscard]] inline uint64_t hashOf(std::span<const std::byte> bytes) noexcept {
    return sc::hash(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
  }

  [[nodiscard]] inline uint32_t countMask(const PageMask &mask) noexcept {
    uint32_t count = 0;
    for (const uint64_t word: mask) {
      count += static_cast<uint32_t>(std::popcount(word));
    }
    return count;
  }

  [[nodiscard]] inline bool isFull(const PageMask &mask) noexcept {
    return std::ranges::all_of(mask, [](uint64_t word) { return word == ~uint64_t{0}; });
  }

  // Appends numbers to what becomes the meta block of a save.
  class MetaWriter {
  public:
    explicit MetaWriter(std::vector<std::byte> &out) : m_out(out) {}

    template<typename T>
    void put(T value) {
      static_assert(std::has_unique_object_representations_v<T>);
      putBytes({reinterpret_cast<const std::byte *>(&value), sizeof(T)});
    }

    template<typename T>
    void putAll(std::span<const T> values) {
      static_assert(std::has_unique_object_representations_v<T>);
      putBytes(std::as_bytes(values));
    }

    void putBytes(std::span<const std::byte> bytes) { m_out.insert(m_out.end(), bytes.begin(), bytes.end()); }

  private:
    std::vector<std::byte> &m_out;
  };

  // Takes numbers from the meta block of a save, which is input from outside:
  // everything comes back false past its end, and a count is checked against
  // what is left before anything is made for it.
  class MetaReader {
  public:
    explicit MetaReader(std::span<const std::byte> bytes) : m_left(bytes) {}

    template<typename T>
    [[nodiscard]] bool get(T &value) noexcept {
      if (m_left.size() < sizeof(T)) {
        return false;
      }
      std::memcpy(&value, m_left.data(), sizeof(T));
      m_left = m_left.subspan(sizeof(T));
      return true;
    }

    template<typename T>
    [[nodiscard]] bool getAll(std::vector<T> &values, uint64_t count) {
      if (count > m_left.size() / sizeof(T)) {
        return false;
      }
      values.resize(static_cast<size_t>(count));
      if (count != 0) {
        std::memcpy(values.data(), m_left.data(), values.size() * sizeof(T));
        m_left = m_left.subspan(values.size() * sizeof(T));
      }
      return true;
    }

    [[nodiscard]] bool getString(std::string &text, uint64_t size) {
      if (size > m_left.size()) {
        return false;
      }
      text.assign(reinterpret_cast<const char *>(m_left.data()), static_cast<size_t>(size));
      m_left = m_left.subspan(static_cast<size_t>(size));
      return true;
    }

    [[nodiscard]] bool getBytes(std::span<const std::byte> &bytes, uint64_t size) noexcept {
      if (size > m_left.size()) {
        return false;
      }
      bytes = m_left.first(static_cast<size_t>(size));
      m_left = m_left.subspan(static_cast<size_t>(size));
      return true;
    }

    [[nodiscard]] bool done() const noexcept { return m_left.empty(); }

  private:
    std::span<const std::byte> m_left;
  };

  struct AlignedDelete {
    std::align_val_t alignment;
    void operator()(std::byte *bytes) const noexcept { ::operator delete(bytes, alignment); }
  };
  using AlignedBytes = std::unique_ptr<std::byte, AlignedDelete>;

  // A page of a column as it was at the snapshot, its values at their slots.
  struct PageCopy {
    uint32_t number = 0;
    PageMask mask{};
    // The mask less what the rules of the schema leave out.
    PageMask saved{};
    AlignedBytes values{nullptr, AlignedDelete{std::align_val_t{1}}};
    // The values in the column itself, for what runs while nothing can change
    // them, instead of a copy.
    const std::byte *view = nullptr;

    [[nodiscard]] const std::byte *data() const noexcept { return view != nullptr ? view : values.get(); }

    // Of a custom component instead of the values: what its write function
    // wrote, where each component of the mask ends in that, in the order of the
    // mask, and where SaveWriter::putEntities put a list.
    std::vector<std::byte> blob;
    std::vector<uint64_t> ends;
    std::vector<uint64_t> lists;
  };

  // Where a member lies and what kind of number it is, for a layout of a component.
  struct LayoutMember {
    uint64_t offset;
    uint64_t size;
    uint64_t alignment;
    uint64_t kind;
  };

  // Part of what a save holds: these numbers stay.
  template<typename Member>
  [[nodiscard]] constexpr uint64_t layoutKind() noexcept {
    if constexpr (std::is_same_v<Member, bool>) {
      return 4;
    } else if constexpr (std::is_floating_point_v<Member>) {
      return 1;
    } else if constexpr (std::is_integral_v<Member>) {
      return std::is_signed_v<Member> ? 2 : 3;
    } else if constexpr (std::is_enum_v<Member>) {
      return 5;
    } else {
      return 0;
    }
  }

  [[nodiscard]] inline uint64_t layoutHash(uint64_t bytes, std::span<const LayoutMember> members) {
    std::vector<uint64_t> hashed{bytes};
    for (const LayoutMember &member: members) {
      hashed.insert(hashed.end(), {member.offset, member.size, member.kind});
    }
    return hashOf(std::as_bytes(std::span{hashed}));
  }

  // A type a structured binding would take apart through tuple_size and get: its
  // members are not what it binds, and what those are called differs by standard
  // library, as for std::array (_M_elems, _Elems).
  template<typename T>
  // NOLINTNEXTLINE(modernize-type-traits): tuple_size_v of a type without one is an error, not false
  concept HasTupleSize = requires { std::tuple_size<T>::value; };

  // What reflection goes into: its members can be bound one by one, whatever they are.
  template<typename T>
  inline constexpr bool isReflectable =
      std::is_aggregate_v<T> && std::is_standard_layout_v<T> && !std::is_empty_v<T> && !HasTupleSize<T>;

  // What arrays hold, of both kinds, also of each other.
  template<typename T>
  struct ArrayElement {
    using type = T;
  };
  template<typename T, size_t N>
  struct ArrayElement<T[N]> : ArrayElement<T> {};
  template<typename T, size_t N>
  struct ArrayElement<std::array<T, N>> : ArrayElement<T> {};
  template<typename T>
  using ArrayElementOf = ArrayElement<std::remove_cv_t<T>>::type;

  // Never read, only named: what spells the name of a member, and has its addresses.
  template<typename T>
  union ReflectObject {
    char none;
    T value;
    constexpr ReflectObject() : none() {}
    constexpr ~ReflectObject() {}
  };
  template<typename T>
  inline constinit ReflectObject<T> reflectObject{};

  // The name of the compiler for the object at the address, with it its member.
  template<auto ADDRESS>
  [[nodiscard]] consteval std::string_view spelledAddress() noexcept {
    return std::string_view{__PRETTY_FUNCTION__};
  }

  // The name of the member in such a spelling: Clang "[ADDRESS = &object.value.speed]",
  // GCC "[with auto ADDRESS = (& object.value.speed); ...]". Part of what a save holds:
  // tests compare what comes out of this on every compiler with a fixed hash.
  [[nodiscard]] consteval std::string_view memberNameIn(std::string_view spelled) noexcept {
    const size_t start = spelled.find("ADDRESS = ");
    std::string_view rest = spelled.substr(start);
    const size_t stop = rest.find_first_of(";]");
    rest = rest.substr(0, stop);
    rest = rest.substr(0, rest.find_last_not_of(" )") + 1);
    return rest.substr(rest.find_last_of(".:> ") + 1);
  }

// Bindings as a pack are C++26; Clang and GCC take them in C++23 with this warning.
// That is what spares a limit on the number of members, as structured bindings
// without a pack would have, and also counts an array as one member.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wc++26-extensions"

  // The names of the members of T, in their order.
  template<typename T>
  [[nodiscard]] consteval auto memberNames() {
    static constexpr T &object = reflectObject<T>.value;
    auto &[... each] = object;
    return std::array<std::string_view, sizeof...(each)>{memberNameIn(spelledAddress<&each>())...};
  }

  // A member as reflect sees it.
  struct DescribedMember {
    // With the structs it lies in, a.b; name is the last part.
    std::string path;
    std::string name;
    uint64_t offset;
    uint64_t size;
    uint64_t kind;
  };

  template<typename T>
  concept HasReflectedMembers = requires { ReflectedMembers<T>::MEMBERS; };

  template<typename T>
  inline constexpr bool canDescribe = isReflectable<T> || HasReflectedMembers<T>;

  // Only called to warn: the compiler names T in what it instantiated this for.
  template<typename T>
  [[deprecated("sc::ecs: reflect sees only the size of this member: name its members with ReflectedMembers, or say "
               "that this is meant with reflectOnlySize")]]
  constexpr void reflectSeesOnlySize() noexcept {}

  // A struct or class in a component that reflect cannot look into: two of its members
  // changing places would not be seen, which is not to go without a word.
  template<typename T>
  constexpr void warnIfOnlySize() noexcept {
    if constexpr ((std::is_class_v<T> || std::is_union_v<T>) && !std::is_empty_v<T> && !canDescribe<T> &&
                  !reflectOnlySize<T>) {
      reflectSeesOnlySize<T>();
    }
  }

  template<typename T>
  void describeMembers(std::vector<DescribedMember> &members, const std::string &prefix, uint64_t base);

  // One member of an object of T at the address, and what lies inside it.
  template<typename T, typename Member>
  void describeMember(std::vector<DescribedMember> &members, const std::string &prefix, uint64_t base, const T &object,
                      const Member &member, std::string_view name) {
    using Inner = ArrayElementOf<Member>;
    static_assert(!std::is_pointer_v<Inner> && !std::is_member_pointer_v<Inner>,
                  "sc::ecs: reflect: a pointer means nothing to a later run; use custom");
    warnIfOnlySize<Inner>();
    const uint64_t offset =
        base + uint64_t{reinterpret_cast<uintptr_t>(&member) - reinterpret_cast<uintptr_t>(&object)};
    std::string path = prefix + std::string{name};
    members.push_back({.path = path,
                       .name = std::string{name},
                       .offset = offset,
                       .size = sizeof(Member),
                       .kind = layoutKind<Inner>()});
    if constexpr (canDescribe<Inner>) {
      describeMembers<Inner>(members, path + ".", offset);
    }
  }

  template<auto MEMBER>
  [[nodiscard]] consteval std::string_view reflectedName() noexcept {
    return memberNameIn(spelledAddress<MEMBER>());
  }

  // Into members those of T, those of a struct or array of structs in it right behind
  // it, each with its offset from base.
  template<typename T>
  void describeMembers(std::vector<DescribedMember> &members, const std::string &prefix, uint64_t base) {
    T &object = reflectObject<T>.value;
    if constexpr (HasReflectedMembers<T>) {
      [&]<size_t... Is>(std::index_sequence<Is...>) {
        (describeMember(members, prefix, base, object, object.*std::get<Is>(ReflectedMembers<T>::MEMBERS),
                        reflectedName<std::get<Is>(ReflectedMembers<T>::MEMBERS)>()),
         ...);
      }(std::make_index_sequence<std::tuple_size_v<std::remove_cvref_t<decltype(ReflectedMembers<T>::MEMBERS)>>>{});
    } else {
      static constexpr auto NAMES = memberNames<T>();
      auto &[... each] = object;
      size_t place = 0;
      // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage): only addresses are taken
      (describeMember(members, prefix, base, object, each, NAMES[place++]), ...);
    }
  }

  template<typename T>
  [[nodiscard]] std::vector<DescribedMember> describedMembers() {
    std::vector<DescribedMember> members;
    describeMembers<T>(members, {}, 0);
    return members;
  }

  // Part of what a save holds: where the members lie, what kind they are, how they
  // are called.
  template<typename T>
  [[nodiscard]] uint64_t hashOfMembers(std::span<const DescribedMember> members) {
    const uint64_t bytes = sizeof(T);
    std::vector<std::byte> hashed;
    const auto start = std::as_bytes(std::span{&bytes, 1});
    hashed.insert(hashed.end(), start.begin(), start.end());
    for (const DescribedMember &member: members) {
      const std::array<uint64_t, 4> numbers{member.offset, member.size, member.kind, member.name.size()};
      const auto fixed = std::as_bytes(std::span{numbers});
      hashed.insert(hashed.end(), fixed.begin(), fixed.end());
      const auto text = std::as_bytes(std::span{member.name});
      hashed.insert(hashed.end(), text.begin(), text.end());
    }
    return hashOf(hashed);
  }

  // Of SaveSchema::reflect.
  template<typename T>
  [[nodiscard]] uint64_t reflectHash() {
    return hashOfMembers<T>(describedMembers<T>());
  }

  // What differs between what a save says and what was looked for, for a person.
  [[nodiscard]] inline std::string describeDifference(std::span<const DescribedMember> saved,
                                                      std::span<const DescribedMember> wanted) {
    std::string out;
    const auto say = [&](const std::string &text) {
      if (!out.empty()) {
        out += "; ";
      }
      out += text;
    };
    for (const DescribedMember &member: wanted) {
      const auto found = std::ranges::find(saved, member.path, &DescribedMember::path);
      if (found == saved.end()) {
        say(member.path + ": not in the save");
      } else if (found->offset != member.offset) {
        say(member.path + ": offset " + std::to_string(member.offset) + ", in the save " +
            std::to_string(found->offset));
      } else if (found->size != member.size) {
        say(member.path + ": " + std::to_string(member.size) + " bytes, in the save " + std::to_string(found->size));
      } else if (found->kind != member.kind) {
        say(member.path + ": another kind of number than in the save");
      }
    }
    for (const DescribedMember &member: saved) {
      if (std::ranges::find(wanted, member.path, &DescribedMember::path) == wanted.end()) {
        say(member.path + ": only in the save");
      }
    }
    return out;
  }

  // Generated functions of a component of reflect that is not just bytes.
  template<typename T>
  inline constexpr bool isStdString = std::is_same_v<T, std::string>;
  template<typename T>
  inline constexpr bool isStdVector = false;
  template<typename E, typename A>
  inline constexpr bool isStdVector<std::vector<E, A>> = true;
  template<typename T>
  inline constexpr bool isStdArray = false;
  template<typename E, size_t N>
  inline constexpr bool isStdArray<std::array<E, N>> = true;
  // What can be bound member by member, whether just bytes or not.
  template<typename T>
  inline constexpr bool canBind =
      std::is_aggregate_v<T> && !std::is_empty_v<T> && !HasTupleSize<T> && !std::is_array_v<T>;

  template<typename T>
  void writeMember(const T &value, SaveWriter &writer);
  template<typename T>
  void readMember(T &value, SaveReader &reader);
  template<typename T>
  void appendSignature(std::string &to, const std::string &path);

  template<typename T>
  void writeMembers(const T &value, SaveWriter &writer) {
    const auto &[... each] = value;
    (writeMember(each, writer), ...);
  }

  template<typename T>
  void readMembers(T &value, SaveReader &reader) {
    auto &[... each] = value;
    (readMember(each, reader), ...);
  }

  template<typename T>
  void writeMember(const T &value, SaveWriter &writer) {
    static_assert(!std::is_pointer_v<T> && !std::is_member_pointer_v<T>,
                  "sc::ecs: reflect: a pointer means nothing to a later run; use custom");
    if constexpr (isStdString<T>) {
      writer.putString(value);
    } else if constexpr (std::is_same_v<T, std::vector<Entity>>) {
      writer.putEntities(value);
    } else if constexpr (isStdVector<T>) {
      using Element = T::value_type;
      static_assert(!std::is_same_v<Element, bool>,
                    "sc::ecs: reflect: vector<bool> has no elements to save; use custom");
      writer.put<uint64_t>(value.size());
      if constexpr (std::is_trivially_copyable_v<Element> && !canBind<Element>) {
        writer.putBytes(std::as_bytes(std::span{value}));
      } else {
        for (const Element &each: value) {
          writeMember(each, writer);
        }
      }
    } else if constexpr (std::is_array_v<T> || isStdArray<T>) {
      for (const auto &each: value) {
        writeMember(each, writer);
      }
    } else if constexpr (canBind<T>) {
      writeMembers(value, writer);
    } else {
      static_assert(std::is_trivially_copyable_v<T>,
                    "sc::ecs: reflect: no way to save this member by itself; write custom functions");
      warnIfOnlySize<T>();
      writer.put(value);
    }
  }

  template<typename T>
  void readMember(T &value, SaveReader &reader) {
    if constexpr (isStdString<T>) {
      value = reader.getString();
    } else if constexpr (std::is_same_v<T, std::vector<Entity>>) {
      value = reader.getEntities();
    } else if constexpr (isStdVector<T>) {
      using Element = T::value_type;
      const auto count = reader.get<uint64_t>();
      // Not more than the bytes left could hold, whatever the number says; a member
      // of no bytes in a save cannot be asked for by more than it has.
      if constexpr (std::is_trivially_copyable_v<Element> && !canBind<Element>) {
        if (count > reader.left() / sizeof(Element)) {
          reader.skip(reader.left() + 1);
          return;
        }
        const std::span<const std::byte> bytes = reader.getBytes(count * sizeof(Element));
        value.resize(static_cast<size_t>(count));
        if (!bytes.empty()) {
          std::memcpy(static_cast<void *>(value.data()), bytes.data(), bytes.size());
        }
      } else {
        if (count > reader.left()) {
          reader.skip(reader.left() + 1);
          return;
        }
        value.resize(static_cast<size_t>(count));
        for (Element &each: value) {
          readMember(each, reader);
          if (reader.failed()) {
            return;
          }
        }
      }
    } else if constexpr (std::is_array_v<T> || isStdArray<T>) {
      for (auto &each: value) {
        readMember(each, reader);
      }
    } else if constexpr (canBind<T>) {
      readMembers(value, reader);
    } else {
      value = reader.get<T>();
    }
  }

  // Of a member with generated functions: names and what it is made of, not where it
  // lies, which standard libraries differ in and the save does not depend on.
  template<typename T>
  void appendMembersSignature(std::string &to, const std::string &path) {
    static constexpr auto NAMES = memberNames<T>();
    T &object = reflectObject<T>.value;
    auto &[... each] = object;
    size_t place = 0;
    (appendSignature<std::remove_cvref_t<decltype(each)>>(to, path + "." + std::string{NAMES[place++]}), ...);
  }

  template<typename T>
  void appendSignature(std::string &to, const std::string &path) {
    if constexpr (isStdString<T>) {
      to += path + ":string;";
    } else if constexpr (isStdVector<T>) {
      to += path + ":vector;";
      appendSignature<typename T::value_type>(to, path + "[]");
    } else if constexpr (std::is_array_v<T>) {
      to += path + ":array" + std::to_string(std::extent_v<T>) + ";";
      appendSignature<std::remove_extent_t<T>>(to, path + "[]");
    } else if constexpr (isStdArray<T>) {
      to += path + ":array" + std::to_string(std::tuple_size_v<T>) + ";";
      appendSignature<typename T::value_type>(to, path + "[]");
    } else if constexpr (canBind<T>) {
      appendMembersSignature<T>(to, path);
    } else {
      to += path + ":" + std::to_string(layoutKind<T>()) + "/" + std::to_string(sizeof(T)) + ";";
    }
  }

  // What Rules::layout with the members of T in their order comes to, for a save
  // that was made with it: looks at no names, nor into members.
  template<typename T>
  [[nodiscard]] uint64_t plainLayoutHash() {
    T &object = reflectObject<T>.value;
    auto &[... each] = object;
    std::vector<LayoutMember> members;
    const auto addOne = [&](const auto &member) {
      using Member = std::remove_cvref_t<decltype(member)>;
      members.push_back(
          {.offset = uint64_t{reinterpret_cast<uintptr_t>(&member) - reinterpret_cast<uintptr_t>(&object)},
           .size = sizeof(Member),
           .alignment = alignof(Member),
           .kind = layoutKind<std::remove_all_extents_t<Member>>()});
    };
    // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage): only addresses are taken
    (addOne(each), ...);
    return layoutHash(sizeof(T), members);
  }

  [[nodiscard]] consteval size_t nameIndex(std::span<const std::string_view> names, std::string_view name) {
    for (size_t i = 0; i < names.size(); ++i) {
      if (names[i] == name) {
        return i;
      }
    }
    return names.size();
  }

  // A member of the same name: the same type, or structs that go on the same way.
  template<typename To, typename From>
  void assignByName(To &to, const From &from);

  // Of the member at I of To, what From has of its name.
  template<typename To, typename From, size_t I, typename ToTied, typename FromTied>
  void copyMemberByName(ToTied &to, const FromTied &from) {
    static constexpr auto TO = memberNames<To>();
    static constexpr auto FROM = memberNames<From>();
    static constexpr size_t AT = nameIndex(FROM, TO[I]);
    if constexpr (AT != FROM.size()) {
      assignByName(std::get<I>(to), std::get<AT>(from));
    }
  }

  template<typename To, typename From, typename ToTied, typename FromTied, size_t... Is>
  void copyMembersByName(ToTied &to, const FromTied &from, std::index_sequence<Is...>) {
    (copyMemberByName<To, From, Is>(to, from), ...);
  }

  // Every member of To that From has by name. Those only To has stay as they are. Goes
  // through ties: Clang 22 crashes on the pack of a binding inside a generic lambda.
  template<typename To, typename From>
  void copyByName(To &to, const From &from) {
    auto &[... toMembers] = to;
    const auto &[... fromMembers] = from;
    auto toTied = std::tie(toMembers...);
    const auto fromTied = std::tie(fromMembers...);
    copyMembersByName<To, From>(toTied, fromTied, std::make_index_sequence<sizeof...(toMembers)>{});
  }

  template<typename To, typename From>
  void assignByName(To &to, const From &from) {
    if constexpr (std::is_same_v<To, From>) {
      std::memcpy(static_cast<void *>(&to), static_cast<const void *>(&from), sizeof(To));
    } else if constexpr (isReflectable<To> && isReflectable<From>) {
      // No drop reaches in here: what would go without a word goes through a function.
      static constexpr auto TO = memberNames<To>();
      static_assert(std::ranges::all_of(memberNames<From>(),
                                        [](std::string_view name) { return nameIndex(TO, name) != TO.size(); }),
                    "sc::ecs: migrateByName: a member inside a struct would be lost; write the function");
      copyByName(to, from);
    } else {
      static_assert(std::is_same_v<To, From>,
                    "sc::ecs: migrateByName: a member of the same name and another type needs a function");
    }
  }

#pragma GCC diagnostic pop

  // Called with a page of the copy, its first index and the generations of its
  // slots: sets the bits of what a test function leaves out.
  using PageTest = std::function<void(const PageCopy &, uint32_t, const uint32_t *, PageMask &)>;
  // Whether a save leaves an entity out.
  using IsGone = std::function<bool(Entity)>;
  // Sets the bits of the components of a page whose handle leads to such one.
  using GoneTest = std::function<void(const PageCopy &, const IsGone &, PageMask &)>;

  // An older layout of a component saved as bytes.
  struct Migration {
    uint32_t from;
    uint64_t oldBytes;
    // What a save of the type it names would say, if it can be told: of
    // SaveSchema::reflect and of Rules::layout. 0 if it cannot.
    uint64_t oldReflectHash = 0;
    uint64_t oldPlainHash = 0;
    std::vector<DescribedMember> oldMembers;
    // Makes the component at the place from the bytes of an old one.
    std::function<void(std::byte *, const std::byte *)> convert;
  };

  // What the schema knows about a component, without the type.
  class SavedColumn {
  public:
    SavedColumn() = default;
    SavedColumn(const SavedColumn &) = delete;
    SavedColumn &operator=(const SavedColumn &) = delete;
    virtual ~SavedColumn() = default;

    [[nodiscard]] virtual size_t index() const = 0;
    [[nodiscard]] virtual uint64_t valueBytes() const noexcept = 0;
    [[nodiscard]] virtual ColumnBase *column(World &world) const = 0;
    // Brings the copy up to the pages of the numbers, using the buffers it has,
    // and returns how many bytes of values that took. With since, only what
    // the ticks of the column or the masks say changed after that tick: the
    // column must have tracked changes since then.
    // With view, the pages only point to the column, and nothing is copied.
    // Buffers of pages it no longer has go to spare, and buffers it needs come
    // from there first.
    virtual size_t copy(World &world, std::span<const uint32_t> numbers, std::vector<PageCopy> &pages,
                        const uint32_t *since, bool view, std::vector<AlignedBytes> &spare) const = 0;
    // How many pages of the numbers would need a buffer for their values.
    [[nodiscard]] virtual size_t buffersMissing(World &world, std::span<const uint32_t> numbers,
                                                const std::vector<PageCopy> &pages) const = 0;
    // A buffer for the values of a page, with its memory fetched from the system.
    [[nodiscard]] virtual AlignedBytes makeWarmBuffer() const = 0;
    // Whether the copy is what the column holds, every component of it.
    [[nodiscard]] virtual bool matches(World &world, std::span<const uint32_t> numbers,
                                       const std::vector<PageCopy> &pages) const = 0;
    [[nodiscard]] virtual bool tracksChanges(World &world) const = 0;
    virtual void expect(World &world, size_t count) const = 0;
    [[nodiscard]] virtual void *startLoad(World &world, uint32_t number, const PageMask &mask) const = 0;
    virtual void finishLoad(World &world, uint32_t number, const PageMask &mask) const = 0;
    virtual void abandonLoad(World &world, uint32_t number, const PageMask &mask) const = 0;
    // Makes the components of the mask at their slots with the read function.
    // What went wrong if the read function read too far, left bytes unread or
    // threw, or the sections do not fit the frame, with none of them left behind;
    // std::bad_alloc comes out. With savedBytes, a frame of a save of bytes: its
    // sections have that size, and no size in front of them.
    [[nodiscard]] virtual std::optional<ReadFailure> loadCustom(std::byte *values, const PageMask &mask,
                                                                std::span<const std::byte> raw, uint32_t version,
                                                                std::optional<uint64_t> savedBytes) const = 0;

    // Empty unless bytes named it.
    std::string name;
    uint32_t version = 0;
    // Written to a save.
    bool saved = false;
    // skip: not in a save, and nobody minds entities that have it.
    bool skipped = false;
    // Whoever has it is left out with all that the entity has, so that no
    // entity is left that has it.
    bool goesWithEntity = false;
    // A rule looks at the mask of its copy.
    bool copyMask = false;
    // A saved component or a test function looks at the values.
    bool copyValues = false;
    // Whose entities keep this component out of a save: skipOn.
    std::vector<const SavedColumn *> skipOn;
    std::vector<PageTest> tests;
    std::vector<GoneTest> goneTests;
    // Goes through SaveSchema::custom.
    bool custom = false;
    // Of Rules::layout or SaveSchema::reflect, 0 without.
    uint64_t layoutHash = 0;
    // Of Rules::acceptHash.
    std::vector<uint64_t> acceptedHashes;
    // Of SaveSchema::reflect: what it hashed.
    std::vector<DescribedMember> layoutMembers;
    std::vector<Migration> migrations;
  };

  // Only here: everything of the type that a save needs.
  template<typename T>
  class TypedColumn final : public SavedColumn {
    using Column = World::ColumnOf<T>;

    static constexpr size_t PAGE_VALUE_BYTES = sizeof(T) * PAGE_SIZE;
    // At a cache line at least, as the memory of a column.
    static constexpr std::align_val_t ALIGNMENT{std::max<size_t>(alignof(T), 64)};

  public:
    [[nodiscard]] size_t index() const override { return componentIndex<T>(); }

    [[nodiscard]] uint64_t valueBytes() const noexcept override { return Column::HAS_VALUE && !custom ? sizeof(T) : 0; }

    [[nodiscard]] ColumnBase *column(World &world) const override { return &world.column<T>(); }

    size_t copy(World &world, std::span<const uint32_t> numbers, std::vector<PageCopy> &pages,
                [[maybe_unused]] const uint32_t *since, [[maybe_unused]] bool view,
                std::vector<AlignedBytes> &spare) const override {
      const Column &column = world.column<T>();
      std::vector<PageCopy> last = std::exchange(pages, {});
      // Those of pages that are gone go on with another page if need be:
      // fetching the memory again costs more than the copy (100 MB, one
      // thread: 44 ms into new small pages, 6.4 ms into used ones).
      for (PageCopy &page: last) {
        if (page.values != nullptr && !column.page(page.number)) {
          spare.push_back(std::move(page.values));
        }
      }
      size_t copied = 0;
      size_t at = 0;
      for (const uint32_t number: numbers) {
        const auto found = column.page(number);
        if (!found) {
          continue;
        }
        while (at < last.size() && last[at].number < number) {
          ++at;
        }
        const bool known = at < last.size() && last[at].number == number;
        PageCopy page = known ? std::move(last[at]) : PageCopy{};
        page.number = number;
        page.view = nullptr;
        // The words whose mask is another, and those that have a component.
        uint64_t differing = 0;
        uint64_t occupied = 0;
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          const uint64_t mask = found.mask[word].load(std::memory_order_relaxed);
          differing |= uint64_t{mask != page.mask[word]} << word;
          occupied |= uint64_t{mask != 0} << word;
          page.mask[word] = mask;
        }
        if (custom) {
          copied += writeCustom(found.values, page);
        }
        if constexpr (Column::HAS_VALUE && std::is_trivially_copyable_v<T>) {
          if (copyValues && view) {
            page.view = reinterpret_cast<const std::byte *>(found.values);
          } else if (copyValues) {
            bool whole = since == nullptr;
            if (page.values == nullptr) {
              whole = true;
              if (spare.empty()) {
                page.values = AlignedBytes{static_cast<std::byte *>(::operator new(PAGE_VALUE_BYTES, ALIGNMENT)),
                                           AlignedDelete{ALIGNMENT}};
              } else {
                page.values = std::move(spare.back());
                spare.pop_back();
              }
            }
            // What lies in a word without a component was never made.
            const uint64_t words = whole ? occupied : occupied & (differing | column.changedWords(number, *since));
            copied += copyWords(found.values, page, words);
          }
        }
        pages.push_back(std::move(page));
      }
      return copied;
    }

    [[nodiscard]] size_t buffersMissing(World &world, std::span<const uint32_t> numbers,
                                        const std::vector<PageCopy> &pages) const override {
      if constexpr (Column::HAS_VALUE && std::is_trivially_copyable_v<T>) {
        if (!copyValues) {
          return 0;
        }
        const Column &column = world.column<T>();
        size_t missing = 0;
        for (const uint32_t number: numbers) {
          if (column.page(number)) {
            const auto found = std::ranges::lower_bound(pages, number, {}, &PageCopy::number);
            missing += found == pages.end() || found->number != number || found->values == nullptr ? 1 : 0;
          }
        }
        return missing;
      } else {
        return 0;
      }
    }

    [[nodiscard]] AlignedBytes makeWarmBuffer() const override {
      AlignedBytes buffer{static_cast<std::byte *>(::operator new(PAGE_VALUE_BYTES, ALIGNMENT)),
                          AlignedDelete{ALIGNMENT}};
      for (size_t at = 0; at < PAGE_VALUE_BYTES; at += memory::OS_PAGE_SIZE) {
        // Volatile: nothing reads it, and the write is what this is for.
        *static_cast<volatile std::byte *>(buffer.get() + at) = std::byte{0};
      }
      return buffer;
    }

    [[nodiscard]] bool matches(World &world, std::span<const uint32_t> numbers,
                               const std::vector<PageCopy> &pages) const override {
      const Column &column = world.column<T>();
      size_t at = 0;
      for (const uint32_t number: numbers) {
        const auto found = column.page(number);
        if (!found) {
          continue;
        }
        if (at == pages.size() || pages[at].number != number) {
          return false;
        }
        const PageCopy &page = pages[at++];
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          if (found.mask[word].load(std::memory_order_relaxed) != page.mask[word]) {
            return false;
          }
          if constexpr (Column::HAS_VALUE && std::is_trivially_copyable_v<T>) {
            if (copyValues) {
              for (uint64_t bits = page.mask[word]; bits != 0; bits &= bits - 1) {
                const size_t slot = (size_t{word} * 64) + static_cast<size_t>(std::countr_zero(bits));
                if (std::memcmp(static_cast<const void *>(found.values + slot), page.values.get() + (slot * sizeof(T)),
                                sizeof(T)) != 0) {
                  return false;
                }
              }
            }
          }
        }
      }
      return at == pages.size();
    }

    [[nodiscard]] bool tracksChanges(World &world) const override { return world.column<T>().tracksChanges(); }

    [[nodiscard]] std::optional<ReadFailure> loadCustom(std::byte *values, const PageMask &mask,
                                                        std::span<const std::byte> raw, uint32_t version,
                                                        std::optional<uint64_t> savedBytes) const override {
      auto *const to = reinterpret_cast<T *>(values);
      const auto destroyUpTo = [&](uint32_t endSlot) noexcept {
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          for (uint64_t bits = mask[word]; bits != 0; bits &= bits - 1) {
            const uint32_t slot = (word * 64) + static_cast<uint32_t>(std::countr_zero(bits));
            if (slot >= endSlot) {
              return;
            }
            std::destroy_at(to + slot);
          }
        }
      };
      std::span<const std::byte> left = raw;
      uint32_t slot = 0;
      try {
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          for (uint64_t bits = mask[word]; bits != 0; bits &= bits - 1) {
            slot = (word * 64) + static_cast<uint32_t>(std::countr_zero(bits));
            uint64_t size = 0;
            if (savedBytes) {
              size = *savedBytes;
            } else {
              uint32_t saved = 0;
              if (left.size() < sizeof(saved)) {
                destroyUpTo(slot);
                return ReadFailure{.slot = slot, .unread = 0};
              }
              std::memcpy(&saved, left.data(), sizeof(saved));
              left = left.subspan(sizeof(saved));
              size = saved;
            }
            if (size > left.size()) {
              destroyUpTo(slot);
              return ReadFailure{.slot = slot, .unread = 0};
            }
            SaveReader reader{left.first(static_cast<size_t>(size)), version};
            left = left.subspan(static_cast<size_t>(size));
            ::new (static_cast<void *>(to + slot)) T(read(reader));
            if (reader.failed() || reader.left() != 0) {
              const uint64_t unread = reader.failed() ? 0 : reader.left();
              destroyUpTo(slot + 1);
              return ReadFailure{.slot = slot, .unread = unread};
            }
          }
        }
      } catch (const std::bad_alloc &) {
        destroyUpTo(slot);
        throw;
      } catch (...) {
        destroyUpTo(slot);
        return ReadFailure{.slot = slot, .unread = 0};
      }
      if (!left.empty()) {
        destroyUpTo(PAGE_SIZE);
        return ReadFailure{.slot = PAGE_SIZE, .unread = 0};
      }
      return std::nullopt;
    }

    std::function<void(const T &, SaveWriter &)> write;
    std::function<T(SaveReader &)> read;
    // Of Rules::readOlder.
    std::vector<std::pair<uint32_t, std::function<T(SaveReader &)>>> older;

    [[nodiscard]] T readOlderVersion(SaveReader &reader) const {
      const auto found =
          std::ranges::find(older, reader.version(), [](const auto &each) -> const uint32_t & { return each.first; });
      if (found == older.end()) {
        throw std::runtime_error("sc::ecs: a version of a component nothing reads");
      }
      return found->second(reader);
    }

    void expect(World &world, size_t count) const override { world.column<T>().expect(count); }

    [[nodiscard]] void *startLoad(World &world, uint32_t number, const PageMask &mask) const override {
      return world.column<T>().startLoad(number, mask);
    }

    void finishLoad(World &world, uint32_t number, const PageMask &mask) const override {
      world.column<T>().finishLoad(number, mask);
    }

    void abandonLoad(World &world, uint32_t number, const PageMask &mask) const override {
      world.column<T>().abandonLoad(number, mask);
    }

  private:
    size_t writeCustom(const T *values, PageCopy &page) const {
      page.blob.clear();
      page.ends.clear();
      page.lists.clear();
      SaveWriter writer{page.blob, page.lists};
      for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
        for (uint64_t bits = page.mask[word]; bits != 0; bits &= bits - 1) {
          write(values[(word * 64) + static_cast<uint32_t>(std::countr_zero(bits))], writer);
          page.ends.push_back(page.blob.size());
        }
      }
      return page.blob.size();
    }

    // The words with a bit in words, a row of them at a time. Returns the bytes.
    static size_t copyWords(const T *from, PageCopy &page, uint64_t words) noexcept {
      auto *const to = page.values.get();
      size_t copied = 0;
      while (words != 0) {
        const auto first = static_cast<size_t>(std::countr_zero(words));
        const auto count = static_cast<size_t>(std::countr_one(words >> first));
        const size_t bytes = count * 64 * sizeof(T);
        std::memcpy(to + (first * 64 * sizeof(T)), static_cast<const void *>(from + (first * 64)), bytes);
        copied += bytes;
        words = first + count < 64 ? words & (~uint64_t{0} << (first + count)) : 0;
      }
      return copied;
    }
  };

  // What the schema knows about a global value of the world.
  class SavedGlobal {
  public:
    SavedGlobal() = default;
    SavedGlobal(const SavedGlobal &) = delete;
    SavedGlobal &operator=(const SavedGlobal &) = delete;
    virtual ~SavedGlobal() = default;

    [[nodiscard]] virtual size_t index() const = 0;
    // What its write function writes into the blob of the page, the lists as
    // for a component. False if the world has no such value.
    [[nodiscard]] virtual bool save(World &world, PageCopy &copy) const = 0;
    // False if the read function read past the end of raw or left some unread.
    [[nodiscard]] virtual bool load(World &world, std::span<const std::byte> raw, uint32_t version) const = 0;

    std::string name;
    uint32_t version = 0;
    // Saved as its bytes, of so many; 0 goes through the functions of its
    // own, which read older versions.
    uint64_t valueBytes = 0;
    // Of a plain struct saved as bytes, see reflectHash; 0 for another one.
    uint64_t layoutHash = 0;
    // Of SaveSchema::acceptGlobalHash.
    std::vector<uint64_t> acceptedHashes;
    std::vector<DescribedMember> layoutMembers;
  };

  // A block of SaveSchema::block.
  struct SavedBlock {
    std::string name;
    uint32_t version;
    std::function<void(SaveWriter &)> write;
    // Empty for one that is only ever read with readSaveBlock.
    std::function<void(SaveReader &)> read;
  };

  template<typename T>
  class TypedGlobal final : public SavedGlobal {
  public:
    [[nodiscard]] size_t index() const override { return globalIndex<T>(); }

    [[nodiscard]] bool save(World &world, PageCopy &copy) const override {
      copy.blob.clear();
      copy.lists.clear();
      const T *const value = std::as_const(world).template tryGlobal<T>();
      if (value == nullptr) {
        return false;
      }
      SaveWriter writer{copy.blob, copy.lists};
      write(*value, writer);
      return true;
    }

    [[nodiscard]] bool load(World &world, std::span<const std::byte> raw, uint32_t saved) const override {
      SaveReader reader{raw, saved};
      T value = read(reader);
      if (reader.failed() || reader.left() != 0) {
        return false;
      }
      world.template setGlobal<T>(std::move(value));
      return true;
    }

    std::function<void(const T &, SaveWriter &)> write;
    std::function<T(SaveReader &)> read;
  };

} // namespace sc::ecs::internal

namespace sc::ecs {

  // A member of an old type that goes with SaveSchema::Rules::migrateByName.
  template<size_t N>
  struct MemberName {
    char text[N]{};
    // NOLINTNEXTLINE(*-explicit-*, *-avoid-c-arrays): what a string literal gives
    consteval MemberName(const char (&from)[N]) { std::copy_n(from, N, text); }
  };

  template<MemberName NAME_OF>
  struct DropMember {
    static constexpr std::string_view NAME{NAME_OF.text};
  };

  template<MemberName NAME_OF>
  inline constexpr DropMember<NAME_OF> drop{};

  // What a save holds of a world, and how a save is read back. A component with
  // entities or a global value that the schema does not name makes
  // WorldSaver::snapshot throw: better than a save that quietly lacks it.
  //
  // Used by a saver and by loadWorld without changing it. Its test functions
  // may be called from another thread than the one of the snapshot, see each.
  class SaveSchema {
  public:
    template<typename T>
    class Rules {
    public:
      // Whoever has U keeps its entity, but T of it stays out of a save. U
      // must be named by the schema itself.
      template<typename U>
      Rules &skipOn() {
        internal::SavedColumn &other = m_schema.template entry<U>();
        other.copyMask = true;
        m_entry.skipOn.push_back(&other);
        return *this;
      }

      // The same for whatever the function returns true for, called with the
      // entity and the component as they were at the snapshot, on the thread
      // of writeTo: it must not use the world, the game goes on meanwhile.
      template<typename Function>
      Rules &skipIf(Function function) {
        static_assert(std::is_invocable_r_v<bool, Function &, Entity, const T &>);
        static_assert(internal::Column<T>::HAS_VALUE, "sc::ecs: skipIf looks at a component with members");
        if (m_entry.custom) {
          throw std::logic_error("sc::ecs: skipIf looks at a copy of the bytes, which a custom component has not");
        }
        m_entry.tests.push_back(makeTest<T>(std::move(function)));
        return *this;
      }

      // T stays out of a save if the entity the function returns is left out
      // of it: for a component that makes no sense without what it points to.
      template<typename Function>
      Rules &skipIfGone(Function function) {
        static_assert(std::is_invocable_r_v<Entity, Function &, const T &>);
        static_assert(internal::Column<T>::HAS_VALUE, "sc::ecs: skipIfGone looks at a component with members");
        if (m_entry.custom) {
          throw std::logic_error("sc::ecs: skipIfGone looks at a copy of the bytes, which a custom component has not");
        }
        m_entry.goneTests.push_back([function = std::move(function)](const internal::PageCopy &page,
                                                                     const internal::IsGone &gone,
                                                                     internal::PageMask &out) mutable {
          const auto *const values = reinterpret_cast<const T *>(page.data());
          for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
            for (uint64_t bits = page.mask[word]; bits != 0; bits &= bits - 1) {
              const uint32_t slot = (word * 64) + static_cast<uint32_t>(std::countr_zero(bits));
              if (gone(function(values[slot]))) {
                out[word] |= bits & -bits;
              }
            }
          }
        });
        return *this;
      }

      // Of a struct reflect made functions for: a save of the older version holds Old
      // instead, read the same way, of which the function makes T. Old is one too, or
      // plain bytes. Without one, that version is damage.
      template<typename Old, typename Function>
      Rules &readOlder(uint32_t from, Function function) {
        static_assert(std::is_invocable_r_v<T, Function &, Old>);
        if (!m_entry.custom || m_entry.layoutHash == 0) {
          throw std::logic_error("sc::ecs: readOlder is for a struct reflect made functions for");
        }
        static_cast<internal::TypedColumn<T> &>(m_entry).older.emplace_back(
            from, [function = std::move(function)](SaveReader &reader) mutable -> T {
              Old old{};
              internal::readMember(old, reader);
              return function(std::move(old));
            });
        return *this;
      }

      // A save that says this about its layout, of the same version or an old type,
      // is taken to be what the schema says: for one that is known to be right though
      // it says otherwise, after a compiler spelt the names of members another way or
      // a member was only renamed. LoadFailure::savedHash has the number to put here.
      // Nothing checks then that it holds, and what it read is what the bytes say.
      Rules &acceptHash(uint64_t hash) {
        if (m_entry.custom && m_entry.layoutHash == 0) {
          throw std::logic_error("sc::ecs: a custom component has no layout to accept");
        }
        m_entry.acceptedHashes.push_back(hash);
        return *this;
      }

      // migrate with the function written for you: every member of T that Old has by
      // name is copied, also in structs in it; those Old has not stay as T{} has them.
      // A member of Old that T has not does not compile unless drop<"name"> says it is
      // to go, so that a renamed one is not lost without a word: for that, write the
      // function. Another type under the same name does not compile either, nor does a
      // member lost inside a struct: drop only names those of Old itself.
      //
      //   schema.reflect<Unit>("game/unit", 2).migrateByName<UnitV1>(1, drop<"oldField">);
      template<typename Old, typename... Drops>
      Rules &migrateByName(uint32_t from, Drops...) {
        static_assert(internal::isReflectable<Old> && internal::isReflectable<T>,
                      "sc::ecs: migrateByName needs plain structs");
        static_assert(std::is_default_constructible_v<T>);
        static constexpr auto OLD = internal::memberNames<Old>();
        static constexpr auto NOW = internal::memberNames<T>();
        static constexpr std::array<std::string_view, sizeof...(Drops)> DROPPED{Drops::NAME...};
        static_assert(std::ranges::all_of(
                          DROPPED, [](std::string_view name) { return internal::nameIndex(OLD, name) != OLD.size(); }),
                      "sc::ecs: migrateByName: drop of a member the old type does not have");
        static_assert(std::ranges::all_of(
                          DROPPED, [](std::string_view name) { return internal::nameIndex(NOW, name) == NOW.size(); }),
                      "sc::ecs: migrateByName: drop of a member the type still has");
        static_assert(std::ranges::all_of(OLD,
                                          [](std::string_view name) {
                                            return internal::nameIndex(NOW, name) != NOW.size() ||
                                                   internal::nameIndex(DROPPED, name) != DROPPED.size();
                                          }),
                      "sc::ecs: migrateByName: a member of the old type would be lost: name it with drop, or if it "
                      "was renamed, write the function");
        return migrate<Old>(from, [](const Old &old) {
          T now{};
          internal::copyByName(now, old);
          return now;
        });
      }

      // Names every member of T, each by where it lies and what kind of number it
      // is, for what the size cannot show: two members that changed places, a float
      // that became an int, without a new version. A save of the same version with
      // another layout is then LoadError::ComponentMismatch. Keep the order of the
      // list; a save without it, and a schema without it, check nothing.
      //
      // Throws std::logic_error for a gap a member would fit in, so one forgotten
      // here shows. That takes a member's alignment from its type: alignas on a
      // member itself cannot be named here.
      template<typename... Members>
      Rules &layout(Members T::*...members) {
        static_assert(sizeof...(Members) != 0);
        if (m_entry.custom) {
          throw std::logic_error("sc::ecs: a custom component reads its layout itself");
        }
        alignas(T) static const std::byte storage[sizeof(T)]{};
        const auto *const object = reinterpret_cast<const T *>(storage);
        std::vector<internal::LayoutMember> list;
        (list.push_back({.offset = uint64_t{reinterpret_cast<uintptr_t>(&(object->*members)) -
                                            reinterpret_cast<uintptr_t>(storage)},
                         .size = sizeof(Members),
                         .alignment = alignof(Members),
                         .kind = internal::layoutKind<std::remove_all_extents_t<Members>>()}),
         ...);
        const uint64_t hash = internal::layoutHash(sizeof(T), list);
        std::ranges::sort(list, {}, &internal::LayoutMember::offset);
        uint64_t end = 0;
        for (const internal::LayoutMember &member: list) {
          if (member.offset != ((end + member.alignment - 1) & ~(member.alignment - 1))) {
            throw std::logic_error("sc::ecs: layout has a gap, is a member missing?");
          }
          end = member.offset + member.size;
        }
        if (sizeof(T) != ((end + alignof(T) - 1) & ~(uint64_t{alignof(T)} - 1))) {
          throw std::logic_error("sc::ecs: layout ends early, is a member missing?");
        }
        m_entry.layoutHash = hash;
        return *this;
      }

      // A save of the given older version holds Old instead, of which the
      // function makes T when it is loaded: T(const Old &). One for every
      // version that is still to be read. An Old that is a plain struct must have been
      // what the save says, if it says: else LoadError::ComponentMismatch, for an Old
      // copied wrong. Whatever it throws but std::bad_alloc
      // counts as damage. It may run on several threads at once. For a T that
      // has lost its members it still runs, and may say that the save is damaged.
      template<typename Old, typename Function>
      Rules &migrate(uint32_t from, Function function) {
        static_assert(std::is_trivially_copyable_v<Old> && std::is_default_constructible_v<Old>,
                      "sc::ecs: an old layout is read as bytes");
        static_assert(std::is_invocable_r_v<T, Function &, const Old &>);
        if (m_entry.custom || from == m_entry.version) {
          throw std::logic_error(
              "sc::ecs: a custom component reads its versions itself; the current one needs nothing");
        }
        uint64_t oldReflectHash = 0;
        uint64_t oldPlainHash = 0;
        std::vector<internal::DescribedMember> oldMembers;
        if constexpr (internal::isReflectable<Old>) {
          oldMembers = internal::describedMembers<Old>();
          oldReflectHash = internal::hashOfMembers<Old>(oldMembers);
          oldPlainHash = internal::plainLayoutHash<Old>();
        }
        m_entry.migrations.push_back(
            {.from = from,
             .oldBytes = sizeof(Old),
             .oldReflectHash = oldReflectHash,
             .oldPlainHash = oldPlainHash,
             .oldMembers = std::move(oldMembers),
             .convert = [function = std::move(function)](std::byte *to, const std::byte *bytes) mutable {
               Old old{};
               std::memcpy(static_cast<void *>(&old), bytes, sizeof(Old));
               if constexpr (internal::Column<T>::HAS_VALUE) {
                 ::new (static_cast<void *>(to)) T(function(std::as_const(old)));
               } else {
                 // Such a column has no place to make it at.
                 static_cast<void>(function(std::as_const(old)));
               }
             }});
        return *this;
      }

    private:
      friend class SaveSchema;
      Rules(SaveSchema &schema, internal::SavedColumn &entry) : m_schema(schema), m_entry(entry) {}

      SaveSchema &m_schema;
      internal::SavedColumn &m_entry;
    };

    // T goes into a save as its bytes. The name stays with it for good, it is
    // what a later build finds it by; the version says that its layout is
    // another. Whatever padding T has goes along, and a pointer in it means
    // nothing to a later run: that is the caller's to see to. Throws
    // std::logic_error for a component or name the schema has already.
    template<typename T>
    Rules<T> bytes(std::string name, uint32_t version) {
      static_assert(std::is_trivially_copyable_v<T>, "sc::ecs: a component saved as bytes must be trivially copyable");
      internal::SavedColumn &found = entry<T>();
      if (found.saved || found.skipped || name.empty() || m_dropped.contains(name) || hasName(name)) {
        throw std::logic_error("sc::ecs: a component or name twice in a SaveSchema");
      }
      found.name = std::move(name);
      found.version = version;
      found.saved = true;
      found.copyMask = true;
      found.copyValues = internal::Column<T>::HAS_VALUE;
      return Rules<T>{*this, found};
    }

    // T goes into a save as its bytes, as with bytes, with what it looks like worked
    // out from T itself, so that it cannot be forgotten or leave a member out: where
    // every member lies, what kind of number it is and how it is called, also inside
    // structs and arrays of structs in it. Whatever of it changes without a new
    // version is LoadError::ComponentMismatch: two members that change places, a float
    // that becomes an int, also a member that is only renamed. What takes it further
    // is a new version, with the old type kept for Rules::migrate or migrateByName.
    // What members mean is not seen.
    //
    // For a plain struct: an aggregate of standard layout, public members and no base
    // class with members of its own, or one ReflectedMembers says the members of.
    // Another one goes through bytes and Rules::layout. A struct without members has
    // nothing to check. Rules work as for bytes. A member that is a class it cannot look
    // into counts by its size alone, with a warning of the compiler: ReflectedMembers
    // looks into it, reflectOnlySize says that this is meant.
    //
    // A struct with std::string, std::vector or arrays of these, also in structs in it,
    // goes through generated functions as custom does, so that they cannot differ:
    // read takes what write wrote, and a vector of entities loses those left out. Its
    // members are checked by name and what they are made of. Older versions go through
    // readOlder. A member it has no way for does not compile: write custom yourself.
    template<typename T>
    Rules<T> reflect(std::string name, uint32_t version) {
      if constexpr (std::is_trivially_copyable_v<T>) {
        static_assert(internal::canDescribe<T> || std::is_empty_v<T>,
                      "sc::ecs: reflect is for an aggregate of standard layout; use bytes and Rules::layout");
        Rules<T> rules = bytes<T>(std::move(name), version);
        if constexpr (!std::is_empty_v<T>) {
          rules.m_entry.layoutMembers = internal::describedMembers<T>();
          rules.m_entry.layoutHash = internal::hashOfMembers<T>(rules.m_entry.layoutMembers);
        }
        return rules;
      } else {
        static_assert(internal::canBind<T> && std::is_default_constructible_v<T>,
                      "sc::ecs: reflect is for an aggregate; write custom functions");
        auto *const typed = &static_cast<internal::TypedColumn<T> &>(entry<T>());
        Rules<T> rules = custom<T>(
            std::move(name), version, [](const T &value, SaveWriter &writer) { internal::writeMembers(value, writer); },
            [typed](SaveReader &reader) {
              if (reader.version() != typed->version) {
                return typed->readOlderVersion(reader);
              }
              T value{};
              internal::readMembers(value, reader);
              return value;
            });
        std::string signature;
        internal::appendMembersSignature<T>(signature, {});
        rules.m_entry.layoutHash = internal::hashOf(std::as_bytes(std::span{signature}));
        return rules;
      }
    }

    // T goes into a save through the functions: write(const T &, SaveWriter &)
    // and T read(SaveReader &), which gets bytes from anywhere and may read
    // older versions through SaveReader::version. The save holds the size of what
    // write wrote for every component, and read gets just that section and has to
    // take all of it, see SaveReader. write runs in the snapshot,
    // for all that have T every time, also with SaveCopy::Changed: it holds the
    // game up for as long as it takes. read may run on several threads at once;
    // whatever it throws but std::bad_alloc counts as damage. Throws
    // std::logic_error as bytes.
    //
    // Takes over from bytes, for a T that can no longer be saved as such: with a
    // higher version, read gets as its section the bytes of one component of a
    // save of an older version, and takes it with get<Old>. Not the other way
    // round: bytes have no function that could read what write wrote.
    template<typename T, typename Write, typename Read>
    Rules<T> custom(std::string name, uint32_t version, Write write, Read read) {
      static_assert(internal::Column<T>::HAS_VALUE, "sc::ecs: a component without members has nothing to write");
      static_assert(std::is_invocable_v<Write &, const T &, SaveWriter &>);
      static_assert(std::is_invocable_r_v<T, Read &, SaveReader &>);
      internal::SavedColumn &found = entry<T>();
      if (found.saved || found.skipped || name.empty() || m_dropped.contains(name) || hasName(name)) {
        throw std::logic_error("sc::ecs: a component or name twice in a SaveSchema");
      }
      found.name = std::move(name);
      found.version = version;
      found.saved = true;
      found.copyMask = true;
      found.custom = true;
      auto &typed = static_cast<internal::TypedColumn<T> &>(found);
      typed.write = std::move(write);
      typed.read = std::move(read);
      return Rules<T>{*this, found};
    }

    // T never goes into a save, on any entity, and need not be copyable.
    template<typename T>
    void skip() {
      internal::SavedColumn &found = entry<T>();
      if (found.saved) {
        throw std::logic_error("sc::ecs: a component both saved and skipped by a SaveSchema");
      }
      found.skipped = true;
    }

    // The global value of the world of type T (World::setGlobal) goes into a
    // save as its bytes, with the same promises as bytes. After loading the
    // world has it, or the value it had is assigned; if the save has none, the
    // world keeps what it has. A handle in it is invalid after loading if its
    // entity was left out. Another version or size is LoadError::ComponentMismatch:
    // the form with functions reads older ones. A plain struct is checked as by
    // reflect, so also two members that change places or a rename are that, and a
    // pointer in it does not compile. A save from before that says nothing, and is
    // not checked.
    template<typename T>
    void global(std::string name, uint32_t version) {
      static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>,
                    "sc::ecs: a global value saved as bytes must be trivially copyable and default constructible");
      addGlobal<T>(
          std::move(name), version, sizeof(T), [](const T &value, SaveWriter &writer) { writer.put(value); },
          [](SaveReader &reader) { return reader.get<T>(); });
      if constexpr (internal::canDescribe<T>) {
        m_globals.back()->layoutMembers = internal::describedMembers<T>();
        m_globals.back()->layoutHash = internal::hashOfMembers<T>(m_globals.back()->layoutMembers);
      }
    }

    // Rules::acceptHash for a global value the schema names already.
    void acceptGlobalHash(std::string_view name, uint64_t hash) {
      const auto found = std::ranges::find_if(m_globals, [&](const auto &each) { return each->name == name; });
      if (found == m_globals.end() || (*found)->valueBytes == 0) {
        throw std::logic_error("sc::ecs: acceptGlobalHash of what is no global value saved as bytes");
      }
      (*found)->acceptedHashes.push_back(hash);
    }

    // The same through functions, as custom, except that read runs on the
    // thread of loadWorld and write for the value every snapshot. Takes over a
    // save of the form with bytes, whose read gets the bytes of the old T.
    template<typename T, typename Write, typename Read>
    void global(std::string name, uint32_t version, Write write, Read read) {
      static_assert(std::is_invocable_v<Write &, const T &, SaveWriter &>);
      static_assert(std::is_invocable_r_v<T, Read &, SaveReader &>);
      addGlobal<T>(std::move(name), version, 0, std::move(write), std::move(read));
    }

    // Entities created with this set of components (World::create<Components...>)
    // go on in their old area after loading: they take up the free indices
    // there and lie next to the entities that were loaded. Without a name a set
    // gets a new area, which only costs that. A set in a save that the schema no
    // longer names is left alone, nothing depends on it.
    template<typename... Components>
    void set(std::string name) {
      static_assert(sizeof...(Components) != 0);
      const size_t index = internal::setIndex<std::remove_cvref_t<Components>...>();
      if (name.empty() || m_dropped.contains(name) || hasName(name) ||
          std::ranges::contains(m_sets, index, &NamedSet::index)) {
        throw std::logic_error("sc::ecs: a set or name twice in a SaveSchema");
      }
      m_sets.push_back({.name = std::move(name), .index = index});
    }

    // A block of the save for what is neither a component nor a global value:
    // the state of scripts, a replay, whatever a mod keeps. What is in it is the
    // caller's own. write(SaveWriter &) runs in the snapshot, so that it holds what
    // goes with the world of that moment; read(SaveReader &) runs in loadWorld on
    // its thread, once all components are there, and may use the world.
    //
    // read gets all of the block and has to take all of it, as for a component,
    // see SaveReader; an older version it reads through SaveReader::version, a
    // newer one is LoadError::ComponentMismatch. Handles in it are invalid after
    // loading if their entity was left out; putEntities takes them out of a list.
    //
    // A load that fails later, on another block too, leaves behind what read did:
    // the world is thrown away then, but what read changed outside of it is not.
    // So read takes what it finds to the side, and the game puts it to use once
    // loadWorld has come back well. Blocks are read in the order they were saved.
    //
    // A block the schema does not name is passed over, also if damaged: it may be
    // somebody else's, unlike a component, which changes the world. One it names
    // and the save has not: read is not called. Both are no error, LoadReport says
    // which they were, and so shows a name spelt wrong.
    template<typename Write, typename Read>
    void block(std::string name, uint32_t version, Write write, Read read) {
      static_assert(std::is_invocable_v<Write &, SaveWriter &>);
      static_assert(std::is_invocable_v<Read &, SaveReader &>);
      addBlock(std::move(name), version, std::move(write), std::move(read));
    }

    // The same for a block that loadWorld has no use for, as a picture for the
    // menu of saves: read it with readSaveBlock, without loading the world.
    template<typename Write>
    void block(std::string name, uint32_t version, Write write) {
      static_assert(std::is_invocable_v<Write &, SaveWriter &>);
      addBlock(std::move(name), version, std::move(write), {});
    }

    // The global value of type T never goes into a save: what is made anew
    // each run, such as the input.
    template<typename T>
    void skipGlobal() {
      const size_t index = internal::globalIndex<T>();
      if (findGlobalIndex(index)) {
        throw std::logic_error("sc::ecs: a global value both saved and skipped by a SaveSchema");
      }
      m_skippedGlobals.push_back(index);
    }

    // What a save calls oldName is what this schema calls newName now, a component,
    // global value, set or block: so a name can change after all, with old saves
    // still loading. Several old names may lead to one. A save holding both names
    // for one component is damaged. Name the last one directly: an alias of an
    // alias is refused. Not for readSaveBlock, which knows no schema.
    void alias(std::string oldName, std::string newName) {
      if (oldName.empty() || newName.empty() || oldName == newName || hasName(oldName) || m_dropped.contains(oldName) ||
          m_aliases.contains(newName)) {
        throw std::logic_error("sc::ecs: an alias of a name in use");
      }
      if (std::ranges::any_of(m_aliases, [&](const auto &each) { return each.second == oldName; })) {
        throw std::logic_error("sc::ecs: an alias of an alias");
      }
      m_aliases.emplace(std::move(oldName), std::move(newName));
    }

    // A component of this name in a save is left out when it is loaded, so
    // that a type may leave the game without making old saves useless. The
    // same for a global value, and a block is then not reported as unused.
    void dropOnLoad(std::string name) {
      if (hasName(name)) {
        throw std::logic_error("sc::ecs: a name both saved and dropped by a SaveSchema");
      }
      m_dropped.insert(std::move(name));
    }

    // Entities with U are not saved at all. After loading they are as if
    // destroyed, so a handle to them is invalid, but nothing of destroy ran.
    template<typename U>
    void skipEntitiesWith() {
      internal::SavedColumn &found = entry<U>();
      found.copyMask = true;
      found.goesWithEntity = true;
      m_entitiesWith.push_back(&found);
    }

    // The same for the entities with U the function returns true for, with
    // the entity and U as they were at the snapshot, on the thread of writeTo:
    // it must not use the world. U must be named by the schema if entities
    // with it remain.
    template<typename U, typename Function>
    void skipEntitiesIf(Function function) {
      static_assert(std::is_invocable_r_v<bool, Function &, Entity, const U &>);
      static_assert(std::is_trivially_copyable_v<U> && internal::Column<U>::HAS_VALUE,
                    "sc::ecs: a test of skipEntitiesIf looks at a copy of a component with members");
      internal::SavedColumn &found = entry<U>();
      found.copyMask = true;
      found.copyValues = true;
      m_entityTests.push_back({.column = &found, .test = makeTest<U>(std::move(function))});
    }

    // The same for every living entity, called in the snapshot: it blocks the
    // game for all of them, in return for looking at anything it likes.
    template<typename Function>
    void skipEntitiesIf(Function function) {
      static_assert(std::is_invocable_r_v<bool, Function &, Entity>);
      m_livingTests.emplace_back(
          [function = std::move(function)](Entity entity) mutable -> bool { return function(entity); });
    }

  private:
    friend class WorldSaver;
    friend std::expected<LoadReport, LoadFailure> loadWorld(World &, const SaveSchema &, std::span<const std::byte>,
                                                            std::span<const io::Codec *const>, size_t);

    void addBlock(std::string name, uint32_t version, std::function<void(SaveWriter &)> write,
                  std::function<void(SaveReader &)> read) {
      if (name.empty() || m_dropped.contains(name) || hasName(name)) {
        throw std::logic_error("sc::ecs: a block or name twice in a SaveSchema");
      }
      m_blocks.push_back(
          {.name = std::move(name), .version = version, .write = std::move(write), .read = std::move(read)});
    }

    struct NamedSet {
      std::string name;
      size_t index;
    };

    struct EntityTest {
      internal::SavedColumn *column;
      internal::PageTest test;
    };

    template<typename T>
    internal::SavedColumn &entry() {
      const size_t index = internal::componentIndex<T>();
      for (const std::unique_ptr<internal::SavedColumn> &each: m_entries) {
        if (each->index() == index) {
          return *each;
        }
      }
      m_entries.push_back(std::make_unique<internal::TypedColumn<T>>());
      return *m_entries.back();
    }

    template<typename T, typename Write, typename Read>
    void addGlobal(std::string name, uint32_t version, uint64_t valueBytes, Write write, Read read) {
      const size_t index = internal::globalIndex<T>();
      if (name.empty() || m_dropped.contains(name) || hasName(name) || findGlobalIndex(index) ||
          std::ranges::contains(m_skippedGlobals, index)) {
        throw std::logic_error("sc::ecs: a global value or name twice in a SaveSchema");
      }
      auto global = std::make_unique<internal::TypedGlobal<T>>();
      global->name = std::move(name);
      global->version = version;
      global->valueBytes = valueBytes;
      global->write = std::move(write);
      global->read = std::move(read);
      m_globals.push_back(std::move(global));
    }

    [[nodiscard]] bool findGlobalIndex(size_t index) const {
      return std::ranges::any_of(m_globals, [&](const auto &each) { return each->index() == index; });
    }

    [[nodiscard]] const internal::SavedGlobal *findGlobal(std::string_view name) const {
      const auto found = std::ranges::find_if(m_globals, [&](const auto &each) { return each->name == name; });
      return found != m_globals.end() ? found->get() : nullptr;
    }

    template<typename T, typename Function>
    static internal::PageTest makeTest(Function function) {
      return [function = std::move(function)](const internal::PageCopy &page, uint32_t first,
                                              const uint32_t *generations, internal::PageMask &out) mutable {
        const auto *const values = reinterpret_cast<const T *>(page.data());
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          for (uint64_t bits = page.mask[word]; bits != 0; bits &= bits - 1) {
            const uint32_t slot = (word * 64) + static_cast<uint32_t>(std::countr_zero(bits));
            if (function(makeEntity(first + slot, generations[slot]), values[slot])) {
              out[word] |= bits & -bits;
            }
          }
        }
      };
    }

    // What this schema calls a name of a save.
    [[nodiscard]] const std::string &currentName(const std::string &name) const {
      const auto found = m_aliases.find(name);
      return found != m_aliases.end() ? found->second : name;
    }

    [[nodiscard]] bool hasName(std::string_view name) const {
      return std::ranges::any_of(m_aliases, [&](const auto &each) { return each.first == name; }) ||
             findGlobal(name) != nullptr || std::ranges::contains(m_sets, name, &NamedSet::name) ||
             std::ranges::contains(m_blocks, name, &internal::SavedBlock::name) ||
             std::ranges::any_of(m_entries, [&](const auto &each) { return each->name == name; });
    }

    [[nodiscard]] const internal::SavedColumn *findName(std::string_view name) const {
      for (const std::unique_ptr<internal::SavedColumn> &each: m_entries) {
        if (each->saved && each->name == name) {
          return each.get();
        }
      }
      return nullptr;
    }

    std::vector<std::unique_ptr<internal::SavedColumn>> m_entries;
    std::vector<internal::SavedColumn *> m_entitiesWith;
    std::vector<EntityTest> m_entityTests;
    std::vector<std::function<bool(Entity)>> m_livingTests;
    std::vector<std::unique_ptr<internal::SavedGlobal>> m_globals;
    std::vector<size_t> m_skippedGlobals;
    std::vector<NamedSet> m_sets;
    std::vector<internal::SavedBlock> m_blocks;
    ankerl::unordered_dense::set<std::string> m_dropped;
    ankerl::unordered_dense::map<std::string, std::string> m_aliases;
  };

  // How much of a world a snapshot copies.
  enum class SaveCopy : uint8_t {
    // All of it.
    Full,
    // Of a column that tracks changes (World::trackChanges, since before the
    // last snapshot) only the words that changed since the last snapshot: a
    // word of 64 entities with a new tick, or whose components came or went.
    // The rest is all of it, as is the first snapshot of a world and one more
    // than 2^30 ticks after the last, past which ticks can no longer be told
    // apart safely. The same save comes out as with Full.
    //
    // A write counts when the reference is taken, see World::trackChanges, so
    // one through a reference kept from before a snapshot is not seen, and the
    // save would be wrong without a word. A debug build compares all of the
    // copy with the world for that, and throws std::logic_error. A loop that
    // takes a component to write marks all it goes through, written or not.
    Changed,
  };

  // Saves a world in two steps: snapshot copies what is needed at a schedule
  // point, where nothing else runs, and is all that holds the game up; writeTo
  // packs that copy and may run on the background lane while the game goes on.
  //
  // The copy stays between saves, as big as the components it holds, so that
  // no memory has to be fetched for the next one; release gives it back.
  // One thread at a time: no snapshot while writeTo runs.
  class WorldSaver {
  public:
    // Keeps references to both.
    WorldSaver(const SaveSchema &schema, const io::Codec &codec) : m_schema(schema), m_codec(codec) {}
    // Those references would dangle.
    WorldSaver(const SaveSchema &&schema, const io::Codec &codec) = delete;
    WorldSaver(const SaveSchema &schema, const io::Codec &&codec) = delete;
    WorldSaver(const SaveSchema &&schema, const io::Codec &&codec) = delete;

    // A write under way has to be done first: it reads the copy.
    ~WorldSaver() { waitUntilWritten(); }

    WorldSaver(const WorldSaver &) = delete;
    WorldSaver &operator=(const WorldSaver &) = delete;

    // False, with nothing done, while write is still on its way: the last
    // snapshot is not in its file yet, so the game goes on and tries later. A
    // write after a false would put the older snapshot into the new file.
    //
    // Throws std::logic_error for a component with entities that the schema
    // does not name, and whatever a test function of skipEntitiesIf throws;
    // the next snapshot then copies all of it.
    [[nodiscard]] bool snapshot(World &world, SaveCopy how = SaveCopy::Full) {
      if (writing()) {
        return false;
      }
      takeCopies(world, how, false);
#ifndef NDEBUG
      if (how == SaveCopy::Changed && !pagesMatch(world)) {
        throw std::logic_error("sc::ecs: a write the ticks do not show, through a reference kept since a snapshot?");
      }
#endif
      m_copied = true;
      m_ready = true;
      return true;
    }

    // Puts the save of the last snapshot into a file on the background lane:
    // packs it, writes it and makes it the file at the path in one step, see
    // io::AtomicFile. The game goes on; snapshot says false until it is done.
    // Must not be called while one is on its way, and the saver must not go
    // before it is done, which its destructor waits for: with no lane running,
    // for good. The result is the size of the file or why there is none: a disk
    // without room is one of those, the old file stays. An exception of a test
    // function comes out of get.
    [[nodiscard]] threading::BackgroundTask<std::expected<size_t, std::error_code>> write(std::filesystem::path path) {
      return threading::spawn(writeJob(std::move(path)));
    }

    // What write puts on the lane, to run it some other way, with its result
    // back at a schedule point:
    //
    //   tasks.spawn(saver.writeJob("slot1.sav"), [](auto result, Commands commands) { ... });
    //
    // The write counts as on its way from this call on, not only once it runs:
    // a snapshot on the game's thread could otherwise meet its start on the lane.
    // Until the job has run or is gone, snapshot says false and whatever waits
    // for the write waits, also the destructor of the saver and release: on the
    // thread that holds a job which never runs, that is for good. Throws as write.
    class WriteJob {
    public:
      WriteJob(WriteJob &&other) noexcept :
          m_saver(std::exchange(other.m_saver, nullptr)), m_path(std::move(other.m_path)) {}
      WriteJob(const WriteJob &) = delete;
      WriteJob &operator=(const WriteJob &) = delete;
      WriteJob &operator=(WriteJob &&) = delete;
      ~WriteJob() { finish(); }

      std::expected<size_t, std::error_code> operator()() {
        // Before anybody gets the result, who may want to go on right away.
        const Finish finished{*this};
        return m_saver->writeClaimed(m_path);
      }

    private:
      friend class WorldSaver;

      struct Finish {
        WriteJob &job;
        explicit Finish(WriteJob &to) noexcept : job(to) {}
        Finish(const Finish &) = delete;
        Finish &operator=(const Finish &) = delete;
        ~Finish() { job.finish(); }
      };

      WriteJob(WorldSaver &saver, std::filesystem::path path) noexcept : m_saver(&saver), m_path(std::move(path)) {}

      void finish() noexcept {
        if (m_saver != nullptr) {
          std::exchange(m_saver, nullptr)->endWriting();
        }
      }

      WorldSaver *m_saver;
      std::filesystem::path m_path;
    };

    [[nodiscard]] WriteJob writeJob(std::filesystem::path path) {
      startWriting();
      return WriteJob{*this, std::move(path)};
    }

    // Fetches on the background lane the memory the next snapshot would have to
    // fetch, so that it only copies: for a save at a time set in the running game,
    // where what blocks is to be as little as possible. Call it a little ahead:
    // the first snapshot of 1M entities (80 MB) took 33 to 35 ms without it and 7
    // with it, and this call blocks for 0.03 ms, to look up what the world has.
    //
    // Counts as a write on its way, see writeJob: snapshot says false until it is
    // done, and it throws as write if one is on its way. Pages made after this call
    // fetch their memory in the snapshot, as without it. What it fetches stays with
    // the saver until release, like the copy. Not the sizes of custom components and
    // blocks, which are known only once they are written.
    class WarmJob {
    public:
      WarmJob(WarmJob &&other) noexcept :
          m_saver(std::exchange(other.m_saver, nullptr)), m_counts(std::move(other.m_counts)), m_pages(other.m_pages) {}
      WarmJob(const WarmJob &) = delete;
      WarmJob &operator=(const WarmJob &) = delete;
      WarmJob &operator=(WarmJob &&) = delete;
      ~WarmJob() { finish(); }

      void operator()() {
        const Finish finished{*this};
        m_saver->fetch(m_counts, m_pages);
      }

    private:
      friend class WorldSaver;

      struct Finish {
        WarmJob &job;
        explicit Finish(WarmJob &to) noexcept : job(to) {}
        Finish(const Finish &) = delete;
        Finish &operator=(const Finish &) = delete;
        ~Finish() { job.finish(); }
      };

      WarmJob(WorldSaver &saver, std::vector<size_t> counts, size_t pages) noexcept :
          m_saver(&saver), m_counts(std::move(counts)), m_pages(pages) {}

      void finish() noexcept {
        if (m_saver != nullptr) {
          std::exchange(m_saver, nullptr)->endWriting();
        }
      }

      WorldSaver *m_saver;
      std::vector<size_t> m_counts;
      size_t m_pages;
    };

    [[nodiscard]] WarmJob warmJob(World &world) {
      startWriting();
      try {
        std::vector<uint32_t> numbers;
        world.pageNumbers(numbers);
        std::ranges::sort(numbers);
        m_spare.resize(m_schema.m_entries.size());
        m_copies.resize(m_schema.m_entries.size());
        std::vector<size_t> counts(m_schema.m_entries.size(), 0);
        for (size_t i = 0; i < counts.size(); ++i) {
          const internal::SavedColumn &entry = *m_schema.m_entries[i];
          if (entry.copyMask) {
            const size_t missing = entry.buffersMissing(world, numbers, m_copies[i]);
            counts[i] = missing > m_spare[i].size() ? missing - m_spare[i].size() : 0;
          }
        }
        return WarmJob{*this, std::move(counts), numbers.size()};
      } catch (...) {
        endWriting();
        throw;
      }
    }

    [[nodiscard]] threading::BackgroundTask<void> warm(World &world) { return threading::spawn(warmJob(world)); }

    // How many buffers for pages wait for a snapshot: what warm fetched.
    [[nodiscard]] size_t warmPages() const noexcept {
      size_t count = 0;
      for (const std::vector<internal::AlignedBytes> &spare: m_spare) {
        count += spare.size();
      }
      return count;
    }

    // Whether write is on its way.
    [[nodiscard]] bool writing() const noexcept { return m_writing.load(std::memory_order_acquire); }

    void waitUntilWritten() const noexcept { m_writing.wait(true, std::memory_order_acquire); }

    // write on this thread: the save of the last snapshot into a file. Throws
    // as write.
    [[nodiscard]] std::expected<size_t, std::error_code> writeFile(std::filesystem::path path) {
      return writeJob(std::move(path))();
    }

    // Saves the world as it is, at once, for the end of the game or a save the
    // player waits for: holds everything up until the file is on the disk, and
    // packs on the calling thread and at most helpers threads of the pool in
    // return, which took 89 instead of 692 ms for 400 MB of transforms. Reads
    // the columns themselves, without a copy: nothing may run next to it, and
    // Commands not applied yet are not in the save. Waits for a write on its
    // way first. The next snapshot copies all of it, and writeTo needs one.
    //
    // The frames lie in the file in the order they were done, so the file is
    // not the same to the byte as that of writeFile; what is loaded from it is.
    // Throws as snapshot.
    [[nodiscard]] std::expected<size_t, std::error_code> saveNow(World &world, const std::filesystem::path &path,
                                                                 size_t helpers = SIZE_MAX) {
      waitUntilWritten();
      takeCopies(world, SaveCopy::Full, true);
      m_ready = true;
      // Whichever way this ends, the pages point into the columns.
      struct Forget {
        WorldSaver &saver;
        explicit Forget(WorldSaver &to) noexcept : saver(to) {}
        Forget(const Forget &) = delete;
        Forget &operator=(const Forget &) = delete;
        ~Forget() {
          saver.m_ready = false;
          saver.m_prepared = false;
        }
      } forget{*this};
      auto file = io::AtomicFile::create(path, maxImageBytes());
      if (!file) {
        return std::unexpected(file.error());
      }
      const std::span<std::byte> out = file->bytes();
      std::vector<FrameJob> jobs = makeJobs();
      std::atomic<size_t> tail{sizeof(internal::SaveHeader)};
      std::atomic<bool> stop{false};
      std::mutex failureMutex;
      std::exception_ptr failure;
      threading::parallelFor(jobs.size(), 1, helpers, [&](size_t first, size_t last) {
        std::vector<std::byte> gathered;
        std::vector<std::byte> packed;
        for (size_t i = first; i < last && !stop.load(std::memory_order_relaxed); ++i) {
          try {
            FrameJob &job = jobs[i];
            const size_t raw = gatherJob(job, gathered);
            packed.resize(raw != 0 ? std::max(raw, m_codec.maxPacked(raw)) : 0);
            packJob(job, raw, gathered, packed);
            const size_t at = tail.fetch_add(job.packed, std::memory_order_relaxed);
            // A frame of a tag packs to nothing, and packed has no data then.
            if (job.packed != 0) {
              std::memcpy(out.data() + at, packed.data(), job.packed);
            }
            job.offset = at;
          } catch (...) {
            const std::scoped_lock lock{failureMutex};
            failure = std::current_exception();
            stop.store(true, std::memory_order_relaxed);
          }
        }
      });
      if (failure) {
        std::rethrow_exception(failure);
      }
      const size_t size = finish(out, tail.load(std::memory_order_relaxed), jobs);
      if (auto done = file->commit(size); !done) {
        return std::unexpected(done.error());
      }
      return size;
    }

    // Gives the copy back, after a write on its way, which reads it: with no
    // lane running, that is never, see write. Needs a snapshot before the next
    // writeTo, which then copies all of it.
    void release() noexcept {
      waitUntilWritten();
      m_copies.clear();
      m_spare.clear();
      m_ready = false;
      m_prepared = false;
      m_copied = false;
    }

    // How many bytes of components the last snapshot copied.
    [[nodiscard]] size_t copiedBytes() const noexcept { return m_copiedBytes; }

    // Whether the copy is what the world holds right now. Goes through all of
    // it: for finding a write the ticks do not show, see SaveCopy::Changed.
    // False without a copy: before the first snapshot, after release, a
    // snapshot that threw and saveNow, which makes none.
    [[nodiscard]] bool copyMatches(World &world) const { return m_copied && pagesMatch(world); }

    // How much room writeTo needs at most for the last snapshot. Runs the test
    // functions, the first time after a snapshot, and throws what they throw.
    [[nodiscard]] size_t maxImageBytes() {
      prepare();
      size_t total = sizeof(internal::SaveHeader);
      for (size_t i = 0; i < m_copies.size(); ++i) {
        const internal::SavedColumn &entry = *m_schema.m_entries[i];
        if (!entry.saved) {
          continue;
        }
        for (const internal::PageCopy &page: m_copies[i]) {
          const size_t raw = rawBytes(entry, page);
          total += raw != 0 ? std::max(raw, m_codec.maxPacked(raw)) : 0;
        }
      }
      for (size_t i = 0; i < m_blockCopies.size(); ++i) {
        // A list only gets shorter on the way.
        const size_t raw = m_blockCopies[i].blob.size();
        total += sizeof(internal::BlockHead) + m_schema.m_blocks[i].name.size() +
                 (raw != 0 ? std::max(raw, m_codec.maxPacked(raw)) : 0);
      }
      const size_t meta = metaBytesAtMost();
      return total + std::max(meta, m_codec.maxPacked(meta));
    }

    // Writes the save of the last snapshot, and returns its size. Packs right
    // into out, which has maxImageBytes: it may be a mapping of the file, with
    // no other buffer on the way. Touches neither the world nor anything the
    // game uses.
    [[nodiscard]] size_t writeTo(std::span<std::byte> out) {
      prepare();
      std::vector<FrameJob> jobs = makeJobs();
      size_t at = sizeof(internal::SaveHeader);
      std::vector<std::byte> gathered;
      for (FrameJob &job: jobs) {
        const size_t raw = gatherJob(job, gathered);
        packJob(job, raw, gathered, out.subspan(at));
        job.offset = at;
        at += job.packed;
      }
      return finish(out, at, jobs);
    }

  private:
    // A frame of the save: what goes into it, and where it went.
    struct FrameJob {
      size_t entry;
      const internal::PageCopy *page;
      bool full;
      uint32_t codec = io::NONE_CODEC_ID;
      uint64_t offset = 0;
      uint64_t packed = 0;
      uint64_t raw = 0;
      uint64_t hash = 0;
    };

    // On the lane, with nothing else using these but the job that called it.
    void fetch(std::span<const size_t> counts, size_t pages) {
      for (size_t i = 0; i < counts.size(); ++i) {
        for (size_t made = 0; made < counts[i]; ++made) {
          m_spare[i].push_back(m_schema.m_entries[i]->makeWarmBuffer());
        }
      }
      // Sized as save will size them: it then has nothing left to fetch.
      if (m_state.pages.size() < pages) {
        m_state.pages.resize(pages);
        m_state.owners.resize(pages);
        m_state.generations.resize(pages * PAGE_SIZE);
        m_places.resize(pages);
        m_numbers.resize(pages);
      }
    }

    void startWriting() {
      if (m_writing.exchange(true, std::memory_order_acq_rel)) {
        throw std::logic_error("sc::ecs: a save is written already");
      }
    }

    void endWriting() noexcept {
      m_writing.store(false, std::memory_order_release);
      m_writing.notify_all();
    }

    [[nodiscard]] std::expected<size_t, std::error_code> writeClaimed(const std::filesystem::path &path) {
      auto file = io::AtomicFile::create(path, maxImageBytes());
      if (!file) {
        return std::unexpected(file.error());
      }
      const size_t size = writeTo(file->bytes());
      if (auto done = file->commit(size); !done) {
        return std::unexpected(done.error());
      }
      return size;
    }

    [[nodiscard]] bool pagesMatch(World &world) const {
      for (size_t i = 0; i < m_copies.size(); ++i) {
        if (m_schema.m_entries[i]->copyMask && !m_schema.m_entries[i]->matches(world, m_numbers, m_copies[i])) {
          return false;
        }
      }
      return true;
    }

    // Everything of the world that a save needs, as a copy or, with view, as
    // pointers into the columns. Goes through to where the rules can run.
    void takeCopies(World &world, SaveCopy how, bool view) {
      checkNamed(world);
      world.saveEntities(m_state);
      m_ready = false;
      m_prepared = false;
      const bool goesOn =
          how == SaveCopy::Changed && m_copied && m_worldId == world.id() && world.tick() - m_since < MAX_TICKS_APART;
      m_copied = false;
      prepareNumbers();
      m_copies.resize(m_schema.m_entries.size());
      m_spare.resize(m_copies.size());
      m_tracked.resize(m_copies.size(), false);
      m_copiedBytes = 0;
      for (size_t i = 0; i < m_copies.size(); ++i) {
        const internal::SavedColumn &entry = *m_schema.m_entries[i];
        if (entry.copyMask) {
          m_copiedBytes +=
              entry.copy(world, m_numbers, m_copies[i], goesOn && m_tracked[i] ? &m_since : nullptr, view, m_spare[i]);
        } else {
          m_copies[i].clear();
        }
        m_tracked[i] = entry.tracksChanges(world);
      }
      // What is written from here on has a later tick.
      m_since = world.advanceTick() - 1;
      m_worldId = world.id();
      m_blockCopies.resize(m_schema.m_blocks.size());
      for (size_t i = 0; i < m_blockCopies.size(); ++i) {
        internal::PageCopy &copy = m_blockCopies[i];
        copy.blob.clear();
        copy.lists.clear();
        SaveWriter writer{copy.blob, copy.lists};
        m_schema.m_blocks[i].write(writer);
      }
      m_setAreas.clear();
      for (const SaveSchema::NamedSet &set: m_schema.m_sets) {
        m_setAreas.push_back(world.setArea(set.index));
      }
      m_globalCopies.resize(m_schema.m_globals.size());
      for (size_t i = 0; i < m_globalCopies.size(); ++i) {
        m_globalCopies[i].held = m_schema.m_globals[i]->save(world, m_globalCopies[i].page);
      }
      m_dropped.assign(m_numbers.size(), internal::PageMask{});
      runLivingTests();
    }

    // The frames of the last snapshot, by component and page, which is the
    // order loadWorld expects them to be named in.
    [[nodiscard]] std::vector<FrameJob> makeJobs() const {
      std::vector<FrameJob> jobs;
      for (size_t i = 0; i < m_copies.size(); ++i) {
        if (!m_schema.m_entries[i]->saved) {
          continue;
        }
        for (const internal::PageCopy &page: m_copies[i]) {
          if (internal::countMask(page.saved) != 0) {
            jobs.push_back({.entry = i, .page = &page, .full = internal::isFull(page.saved)});
          }
        }
      }
      return jobs;
    }

    // Puts what goes into the frame into gathered, unless it lies in one piece
    // anyway, and returns its size.
    [[nodiscard]] size_t gatherJob(const FrameJob &job, std::vector<std::byte> &gathered) const {
      const internal::SavedColumn &entry = *m_schema.m_entries[job.entry];
      if (entry.custom) {
        gatherCustom(*job.page, gathered);
        return gathered.size();
      }
      const size_t raw = rawBytes(entry, *job.page);
      if (raw != 0 && !job.full) {
        gathered.resize(raw);
        gather(*job.page, static_cast<size_t>(entry.valueBytes()), gathered.data());
      }
      return raw;
    }

    void packJob(FrameJob &job, size_t raw, std::span<const std::byte> gathered, std::span<std::byte> out) const {
      job.raw = raw;
      if (raw != 0) {
        const bool inOnePiece = job.full && !m_schema.m_entries[job.entry]->custom;
        const std::span<const std::byte> source =
            inOnePiece ? std::span<const std::byte>{job.page->data(), raw} : gathered.first(raw);
        job.packed = m_codec.pack(source, out);
        job.codec = m_codec.id();
        if (job.packed >= raw) {
          std::memcpy(out.data(), source.data(), raw);
          job.packed = raw;
          job.codec = io::NONE_CODEC_ID;
        }
      }
      job.hash = internal::hashOf(out.first(static_cast<size_t>(job.packed)));
    }

    // Behind the frames, which end at the place: what to find them by, and the
    // header in front of them. Returns the size of the save.
    size_t finish(std::span<std::byte> out, size_t at, std::span<const FrameJob> jobs) {
      const size_t blocksOffset = at;
      at = writeBlocks(out, at);
      const size_t blocksBytes = at - blocksOffset;
      std::vector<std::byte> meta;
      meta.reserve(metaBytesAtMost());
      internal::MetaWriter writer{meta};
      const auto section = [&](uint32_t id, auto &&body, uint32_t flags = internal::SECTION_REQUIRED) {
        writer.put<uint32_t>(id);
        writer.put<uint32_t>(flags);
        const size_t sizeAt = meta.size();
        writer.put<uint64_t>(0);
        body();
        const uint64_t size = meta.size() - sizeAt - sizeof(uint64_t);
        std::memcpy(meta.data() + sizeAt, &size, sizeof(size));
      };
      section(internal::SECTION_ALLOCATOR, [&] { writeAllocator(writer); });
      section(internal::SECTION_TABLE, [&] { writeTable(writer); });
      section(internal::SECTION_FRAMES, [&] {
        writer.put<uint64_t>(jobs.size());
        for (const FrameJob &job: jobs) {
          writer.put<uint32_t>(m_fileIndex[job.entry]);
          writer.put<uint32_t>(job.page->number);
          writer.put<uint32_t>(job.codec);
          writer.put<uint32_t>(job.full ? internal::FRAME_FULL : 0);
          writer.put<uint64_t>(job.offset);
          writer.put<uint64_t>(job.packed);
          writer.put<uint64_t>(job.raw);
          writer.put<uint64_t>(job.hash);
          if (!job.full) {
            writer.putAll<uint64_t>(job.page->saved);
          }
        }
      });
      section(internal::SECTION_GLOBALS, [&] { writeGlobals(writer); });
      section(internal::SECTION_SETS, [&] { writeSets(writer); });
      section(internal::SECTION_GLOBAL_LAYOUTS, [&] { writeGlobalLayouts(writer); }, 0);
      section(internal::SECTION_LAYOUT_MEMBERS, [&] { writeLayoutMembers(writer); }, 0);
      internal::checkSavedBytes(meta.size(), internal::MAX_META_BYTES, "what a save holds apart from components");

      const size_t metaOffset = at;
      size_t metaPacked = m_codec.pack(meta, out.subspan(at));
      uint32_t metaCodec = m_codec.id();
      if (metaPacked >= meta.size()) {
        std::memcpy(out.data() + at, meta.data(), meta.size());
        metaPacked = meta.size();
        metaCodec = io::NONE_CODEC_ID;
      }
      at += metaPacked;

      internal::SaveHeader header{
          .magic = internal::SAVE_MAGIC,
          .headerHash = 0,
          .headerBytes = sizeof(internal::SaveHeader),
          .flags = 0,
          .format = internal::FORMAT_VERSION,
          .metaCodec = metaCodec,
          .indexBits = INDEX_BITS,
          .pageBits = PAGE_BITS,
          .metaOffset = metaOffset,
          .metaPacked = metaPacked,
          .metaRaw = meta.size(),
          .metaHash = internal::hashOf(out.subspan(metaOffset, metaPacked)),
          .fileBytes = at,
          .blocksOffset = blocksOffset,
          .blocksBytes = blocksBytes,
      };
      header.headerHash = internal::hashOf(std::as_bytes(std::span{&header, 1}).subspan(internal::HEADER_HASHED_FROM));
      std::memcpy(out.data(), &header, sizeof(header));
      return at;
    }

    struct PagePlace {
      uint32_t number;
      uint32_t place;
    };

    // Of a custom component at most: its lists may lose entities on the way.
    [[nodiscard]] static size_t rawBytes(const internal::SavedColumn &entry, const internal::PageCopy &page) noexcept {
      if (entry.custom) {
        return page.blob.size() + (page.ends.size() * sizeof(uint32_t));
      }
      return size_t{internal::countMask(page.saved)} * entry.valueBytes();
    }

    // Nobody else knows whether a column of the world has components the
    // schema does not name; entities left out with theirs need no name.
    void checkNamed(World &world) const {
      std::vector<const internal::ColumnBase *> named;
      named.reserve(m_schema.m_entries.size());
      for (const std::unique_ptr<internal::SavedColumn> &entry: m_schema.m_entries) {
        if (entry->saved || entry->skipped || entry->goesWithEntity) {
          named.push_back(entry->column(world));
        }
      }
      for (const internal::ColumnBase *const column: world.columns()) {
        if (std::ranges::find(named, column) == named.end() && column->hasComponents()) {
          throw std::logic_error("sc::ecs: a component with entities that the SaveSchema does not name: " +
                                 std::string{column->typeName()});
        }
      }
      const std::span<const std::string_view> globals = world.globalNames();
      for (size_t index = 0; index < globals.size(); ++index) {
        if (!globals[index].empty() && !m_schema.findGlobalIndex(index) &&
            !std::ranges::contains(m_schema.m_skippedGlobals, index)) {
          throw std::logic_error("sc::ecs: a global value that the SaveSchema does not name: " +
                                 std::string{globals[index]});
        }
      }
    }

    void prepareNumbers() {
      const size_t pages = m_state.pages.size();
      m_places.resize(pages);
      m_numbers.resize(pages);
      for (uint32_t place = 0; place < pages; ++place) {
        m_places[place] = {.number = m_state.pages[place], .place = place};
      }
      std::ranges::sort(m_places, {}, &PagePlace::number);
      for (size_t i = 0; i < pages; ++i) {
        m_numbers[i] = m_places[i].number;
      }
    }

    [[nodiscard]] const uint32_t *generationsAt(size_t sorted) const noexcept {
      return m_state.generations.data() + (size_t{m_places[sorted].place} * PAGE_SIZE);
    }

    [[nodiscard]] size_t sortedOf(uint32_t number) const noexcept {
      return static_cast<size_t>(std::ranges::lower_bound(m_numbers, number) - m_numbers.begin());
    }

    // Goes through the living entities, which are those not among the free.
    void runLivingTests() {
      if (m_schema.m_livingTests.empty()) {
        return;
      }
      std::vector<internal::PageMask> living(m_numbers.size());
      for (internal::PageMask &mask: living) {
        mask.fill(~uint64_t{0});
      }
      for (const AllocatorArea &area: m_state.areas) {
        for (const uint32_t index: area.free) {
          const uint32_t slot = index & (PAGE_SIZE - 1);
          living[sortedOf(index >> PAGE_BITS)][slot / 64] &= ~(uint64_t{1} << (slot % 64));
        }
      }
      for (size_t i = 0; i < living.size(); ++i) {
        const uint32_t first = m_numbers[i] << PAGE_BITS;
        const uint32_t *const generations = generationsAt(i);
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          for (uint64_t bits = living[i][word]; bits != 0; bits &= bits - 1) {
            const uint32_t slot = (word * 64) + static_cast<uint32_t>(std::countr_zero(bits));
            const Entity entity = makeEntity(first + slot, generations[slot]);
            if (std::ranges::any_of(m_schema.m_livingTests, [&](const auto &test) { return test(entity); })) {
              m_dropped[i][word] |= bits & -bits;
            }
          }
        }
      }
    }

    // What the rules leave out: on the copy, so that it may run off the game's
    // threads. Once per snapshot, as it gives the left out entities up.
    void prepare() {
      if (!m_ready) {
        throw std::logic_error("sc::ecs: a save without a snapshot");
      }
      if (m_prepared) {
        return;
      }
      const auto copyOf = [&](const internal::SavedColumn *column) -> const std::vector<internal::PageCopy> & {
        const auto at =
            std::ranges::find_if(m_schema.m_entries, [&](const auto &each) { return each.get() == column; });
        return m_copies[static_cast<size_t>(at - m_schema.m_entries.begin())];
      };
      for (const internal::SavedColumn *const with: m_schema.m_entitiesWith) {
        for (const internal::PageCopy &page: copyOf(with)) {
          internal::PageMask &dropped = m_dropped[sortedOf(page.number)];
          for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
            dropped[word] |= page.mask[word];
          }
        }
      }
      for (const SaveSchema::EntityTest &each: m_schema.m_entityTests) {
        for (const internal::PageCopy &page: copyOf(each.column)) {
          const size_t sorted = sortedOf(page.number);
          each.test(page, page.number << PAGE_BITS, generationsAt(sorted), m_dropped[sorted]);
        }
      }
      const internal::IsGone isGone = [this](Entity entity) { return gone(entity); };
      for (size_t i = 0; i < m_copies.size(); ++i) {
        const internal::SavedColumn &entry = *m_schema.m_entries[i];
        for (internal::PageCopy &page: m_copies[i]) {
          const size_t sorted = sortedOf(page.number);
          internal::PageMask left{};
          for (const internal::PageTest &test: entry.tests) {
            test(page, page.number << PAGE_BITS, generationsAt(sorted), left);
          }
          for (const internal::GoneTest &test: entry.goneTests) {
            test(page, isGone, left);
          }
          for (const internal::SavedColumn *const other: entry.skipOn) {
            const std::vector<internal::PageCopy> &pages = copyOf(other);
            const auto found = std::ranges::lower_bound(pages, page.number, {}, &internal::PageCopy::number);
            if (found != pages.end() && found->number == page.number) {
              for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
                left[word] |= found->mask[word];
              }
            }
          }
          for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
            page.saved[word] = page.mask[word] & ~m_dropped[sorted][word] & ~left[word];
          }
        }
      }
      giveUpDropped();
      m_prepared = true;
    }

    // Whether the save leaves the entity out. No more than that: a handle of
    // an entity that was gone before stays what it is, invalid.
    [[nodiscard]] bool gone(Entity entity) const noexcept {
      const uint32_t index = indexOf(entity);
      const size_t sorted = sortedOf(index >> PAGE_BITS);
      if (sorted == m_numbers.size() || m_numbers[sorted] != index >> PAGE_BITS) {
        return false;
      }
      const uint32_t slot = index & (PAGE_SIZE - 1);
      return ((m_dropped[sorted][slot / 64] >> (slot % 64)) & 1u) != 0;
    }

    // A left out entity is as if destroyed: a new generation, and its index is
    // free. Only in the state of this save, the world does not hear of it.
    void giveUpDropped() {
      for (size_t i = 0; i < m_dropped.size(); ++i) {
        const uint32_t place = m_places[i].place;
        const auto owner = uint32_t{m_state.owners[place]};
        std::vector<uint32_t> *free = nullptr;
        uint32_t *const generations = m_state.generations.data() + (size_t{place} * PAGE_SIZE);
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          for (uint64_t bits = m_dropped[i][word]; bits != 0; bits &= bits - 1) {
            if (free == nullptr) {
              free = &std::ranges::lower_bound(m_state.areas, owner, {}, &AllocatorArea::number)->free;
            }
            const uint32_t slot = (word * 64) + static_cast<uint32_t>(std::countr_zero(bits));
            ++generations[slot];
            free->push_back((m_numbers[i] << PAGE_BITS) + slot);
          }
        }
      }
    }

    // Every number the meta block holds, for the room writeTo asks for.
    [[nodiscard]] size_t metaBytesAtMost() const {
      size_t bytes = (internal::SECTION_COUNT * ((2 * sizeof(uint32_t)) + sizeof(uint64_t))) + (2 * sizeof(uint64_t)) +
                     (m_state.pages.size() * sizeof(uint32_t)) + (m_state.owners.size() * sizeof(uint16_t)) +
                     (m_state.generations.size() * sizeof(uint32_t));
      for (const AllocatorArea &area: m_state.areas) {
        bytes += (2 * sizeof(uint32_t)) + sizeof(uint64_t) + (area.free.size() * sizeof(uint32_t));
      }
      bytes += sizeof(uint64_t) * 2;
      for (size_t i = 0; i < m_copies.size(); ++i) {
        const internal::SavedColumn &entry = *m_schema.m_entries[i];
        if (entry.saved) {
          bytes += (sizeof(uint32_t) * 2) + (sizeof(uint64_t) * 3) + entry.name.size();
          bytes += m_copies[i].size() * (FRAME_BYTES + sizeof(internal::PageMask));
        }
      }
      bytes += (sizeof(uint64_t) * 3) + layoutMembersBytes();
      for (const SaveSchema::NamedSet &set: m_schema.m_sets) {
        bytes += sizeof(uint64_t) + sizeof(uint32_t) + set.name.size();
      }
      for (size_t i = 0; i < m_globalCopies.size(); ++i) {
        // A list only gets shorter on the way.
        bytes += (sizeof(uint64_t) * 2) + sizeof(uint32_t) + m_schema.m_globals[i]->name.size() +
                 m_globalCopies[i].page.blob.size();
        bytes += (sizeof(uint64_t) * 2) + m_schema.m_globals[i]->name.size();
      }
      return bytes;
    }

    // Each behind the other, from the place on. Returns where they end.
    [[nodiscard]] size_t writeBlocks(std::span<std::byte> out, size_t at) const {
      std::vector<std::byte> gathered;
      for (size_t i = 0; i < m_blockCopies.size(); ++i) {
        const internal::SavedBlock &block = m_schema.m_blocks[i];
        gatherGlobal(m_blockCopies[i], gathered);
        internal::checkSavedBytes(gathered.size(), internal::MAX_BLOCK_BYTES, "a block");
        const size_t nameAt = at + sizeof(internal::BlockHead);
        const size_t dataAt = nameAt + block.name.size();
        std::memcpy(out.data() + nameAt, block.name.data(), block.name.size());
        internal::BlockHead head{.headHash = 0,
                                 .nameBytes = block.name.size(),
                                 .packed = 0,
                                 .raw = gathered.size(),
                                 .hash = 0,
                                 .version = block.version,
                                 .codec = io::NONE_CODEC_ID};
        if (!gathered.empty()) {
          head.packed = m_codec.pack(gathered, out.subspan(dataAt));
          head.codec = m_codec.id();
          if (head.packed >= gathered.size()) {
            std::memcpy(out.data() + dataAt, gathered.data(), gathered.size());
            head.packed = gathered.size();
            head.codec = io::NONE_CODEC_ID;
          }
        }
        head.hash = internal::hashOf(out.subspan(dataAt, static_cast<size_t>(head.packed)));
        std::memcpy(out.data() + at, &head, sizeof(head));
        head.headHash = internal::hashOf(out.subspan(at + internal::BLOCK_HASHED_FROM,
                                                     sizeof(head) - internal::BLOCK_HASHED_FROM + block.name.size()));
        std::memcpy(out.data() + at, &head, sizeof(head));
        at = dataAt + static_cast<size_t>(head.packed);
      }
      return at;
    }

    // An area that owns no page is not in the state: its set starts anew.
    [[nodiscard]] bool inState(uint32_t area) const {
      const auto found = std::ranges::lower_bound(m_state.areas, area, {}, &AllocatorArea::number);
      return found != m_state.areas.end() && found->number == area;
    }

    void writeSets(internal::MetaWriter &writer) const {
      uint64_t count = 0;
      for (const uint32_t area: m_setAreas) {
        count += area != 0 && inState(area) ? 1 : 0;
      }
      writer.put<uint64_t>(count);
      for (size_t i = 0; i < m_setAreas.size(); ++i) {
        if (m_setAreas[i] != 0 && inState(m_setAreas[i])) {
          const std::string &name = m_schema.m_sets[i].name;
          writer.put<uint64_t>(name.size());
          writer.putBytes(std::as_bytes(std::span{name}));
          writer.put<uint32_t>(m_setAreas[i]);
        }
      }
    }

    void writeLayoutMembers(internal::MetaWriter &writer) const {
      const auto describe = [&](const std::string &name, std::span<const internal::DescribedMember> members) {
        writer.put<uint64_t>(name.size());
        writer.putBytes(std::as_bytes(std::span{name}));
        writer.put<uint64_t>(members.size());
        for (const internal::DescribedMember &member: members) {
          writer.put<uint64_t>(member.path.size());
          writer.putBytes(std::as_bytes(std::span{member.path}));
          writer.put<uint64_t>(member.offset);
          writer.put<uint64_t>(member.size);
          writer.put<uint64_t>(member.kind);
        }
      };
      for (const auto &entry: m_schema.m_entries) {
        if (entry->saved && !entry->layoutMembers.empty()) {
          describe(entry->name, entry->layoutMembers);
        }
      }
      for (size_t i = 0; i < m_globalCopies.size(); ++i) {
        if (m_globalCopies[i].held && !m_schema.m_globals[i]->layoutMembers.empty()) {
          describe(m_schema.m_globals[i]->name, m_schema.m_globals[i]->layoutMembers);
        }
      }
    }

    [[nodiscard]] size_t layoutMembersBytes() const {
      size_t bytes = 0;
      const auto count = [&](const std::string &name, std::span<const internal::DescribedMember> members) {
        bytes += (2 * sizeof(uint64_t)) + name.size();
        for (const internal::DescribedMember &member: members) {
          bytes += (4 * sizeof(uint64_t)) + member.path.size();
        }
      };
      for (const auto &entry: m_schema.m_entries) {
        count(entry->name, entry->layoutMembers);
      }
      for (const auto &global: m_schema.m_globals) {
        count(global->name, global->layoutMembers);
      }
      return bytes;
    }

    void writeGlobalLayouts(internal::MetaWriter &writer) const {
      uint64_t count = 0;
      for (size_t i = 0; i < m_globalCopies.size(); ++i) {
        count += m_globalCopies[i].held && m_schema.m_globals[i]->layoutHash != 0 ? 1 : 0;
      }
      writer.put<uint64_t>(count);
      for (size_t i = 0; i < m_globalCopies.size(); ++i) {
        const internal::SavedGlobal &global = *m_schema.m_globals[i];
        if (m_globalCopies[i].held && global.layoutHash != 0) {
          writer.put<uint64_t>(global.name.size());
          writer.putBytes(std::as_bytes(std::span{global.name}));
          writer.put<uint64_t>(global.layoutHash);
        }
      }
    }

    void writeGlobals(internal::MetaWriter &writer) const {
      const auto held = std::ranges::count_if(m_globalCopies, &GlobalCopy::held);
      writer.put<uint64_t>(static_cast<uint64_t>(held));
      std::vector<std::byte> gathered;
      for (size_t i = 0; i < m_globalCopies.size(); ++i) {
        if (!m_globalCopies[i].held) {
          continue;
        }
        const internal::SavedGlobal &global = *m_schema.m_globals[i];
        gatherGlobal(m_globalCopies[i].page, gathered);
        writer.put<uint64_t>(global.name.size());
        writer.putBytes(std::as_bytes(std::span{global.name}));
        writer.put<uint32_t>(global.version);
        writer.put<uint64_t>(gathered.size());
        writer.putBytes(gathered);
      }
    }

    // What the write function wrote, with what is left out taken out of its
    // lists.
    void gatherGlobal(const internal::PageCopy &page, std::vector<std::byte> &to) const {
      to.clear();
      uint64_t from = 0;
      for (const uint64_t at: page.lists) {
        to.insert(to.end(), page.blob.begin() + static_cast<std::ptrdiff_t>(from),
                  page.blob.begin() + static_cast<std::ptrdiff_t>(at));
        from = appendList(page, at, to);
      }
      to.insert(to.end(), page.blob.begin() + static_cast<std::ptrdiff_t>(from), page.blob.end());
    }

    void writeAllocator(internal::MetaWriter &writer) const {
      writer.put<uint64_t>(m_state.pages.size());
      writer.put<uint64_t>(m_state.areas.size());
      writer.putAll<uint32_t>(m_state.pages);
      writer.putAll<uint16_t>(m_state.owners);
      writer.putAll<uint32_t>(m_state.generations);
      for (const AllocatorArea &area: m_state.areas) {
        writer.put<uint32_t>(area.number);
        writer.put<uint32_t>(area.cursor);
        writer.put<uint64_t>(area.free.size());
        writer.putAll<uint32_t>(area.free);
      }
    }

    void writeTable(internal::MetaWriter &writer) {
      m_fileIndex.assign(m_copies.size(), 0);
      uint64_t count = 0;
      for (const auto &entry: m_schema.m_entries) {
        count += entry->saved ? 1 : 0;
      }
      writer.put<uint64_t>(count);
      uint32_t next = 0;
      for (size_t i = 0; i < m_copies.size(); ++i) {
        const internal::SavedColumn &entry = *m_schema.m_entries[i];
        if (!entry.saved) {
          continue;
        }
        m_fileIndex[i] = next++;
        writer.put<uint64_t>(entry.name.size());
        writer.putBytes(std::as_bytes(std::span{entry.name}));
        writer.put<uint32_t>(entry.version);
        writer.put<uint32_t>(entry.custom ? internal::KIND_CUSTOM : internal::KIND_BYTES);
        writer.put<uint64_t>(entry.valueBytes());
        writer.put<uint64_t>(entry.layoutHash);
      }
    }

    // What the write function wrote for the components that are saved, each with
    // its size in front, and what is left out taken out of their lists.
    void gatherCustom(const internal::PageCopy &page, std::vector<std::byte> &to) const {
      to.clear();
      size_t place = 0;
      size_t list = 0;
      uint64_t start = 0;
      for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
        for (uint64_t bits = page.mask[word]; bits != 0; bits &= bits - 1) {
          const uint64_t end = page.ends[place++];
          const bool saved = (page.saved[word] & (bits & -bits)) != 0;
          const size_t sizeAt = to.size();
          if (saved) {
            to.resize(sizeAt + sizeof(uint32_t));
          }
          uint64_t from = start;
          while (list < page.lists.size() && page.lists[list] < end) {
            const uint64_t at = page.lists[list++];
            if (saved) {
              to.insert(to.end(), page.blob.begin() + static_cast<std::ptrdiff_t>(from),
                        page.blob.begin() + static_cast<std::ptrdiff_t>(at));
              from = appendList(page, at, to);
            }
          }
          if (saved) {
            to.insert(to.end(), page.blob.begin() + static_cast<std::ptrdiff_t>(from),
                      page.blob.begin() + static_cast<std::ptrdiff_t>(end));
            const size_t size = to.size() - sizeAt - sizeof(uint32_t);
            if (size > UINT32_MAX) {
              throw std::length_error("sc::ecs: a component that writes 4 GiB or more");
            }
            const auto stored = static_cast<uint32_t>(size);
            std::memcpy(to.data() + sizeAt, &stored, sizeof(stored));
          }
          start = end;
        }
      }
      internal::checkSavedBytes(to.size(), internal::MAX_CUSTOM_FRAME_BYTES, "custom components of a page");
    }

    // The list at the place of the blob without what is left out, and where
    // the blob goes on behind it.
    uint64_t appendList(const internal::PageCopy &page, uint64_t at, std::vector<std::byte> &to) const {
      uint64_t count = 0;
      std::memcpy(&count, page.blob.data() + at, sizeof(count));
      const size_t countAt = to.size();
      to.resize(countAt + sizeof(count));
      uint64_t kept = 0;
      for (uint64_t i = 0; i < count; ++i) {
        Entity entity{};
        const std::byte *const bytes = page.blob.data() + at + sizeof(count) + (i * sizeof(Entity));
        std::memcpy(&entity, bytes, sizeof(Entity));
        if (!gone(entity)) {
          to.insert(to.end(), bytes, bytes + sizeof(Entity));
          ++kept;
        }
      }
      std::memcpy(to.data() + countAt, &kept, sizeof(kept));
      return at + sizeof(count) + (count * sizeof(Entity));
    }

    static void gather(const internal::PageCopy &page, size_t valueBytes, std::byte *to) noexcept {
      const std::byte *const from = page.data();
      for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
        for (uint64_t bits = page.saved[word]; bits != 0; bits &= bits - 1) {
          const size_t slot = (size_t{word} * 64) + static_cast<size_t>(std::countr_zero(bits));
          std::memcpy(to, from + (slot * valueBytes), valueBytes);
          to += valueBytes;
        }
      }
    }

    using AllocatorArea = internal::AllocatorState::Area;

    struct GlobalCopy {
      bool held = false;
      internal::PageCopy page;
    };

    // Without the mask.
    static constexpr size_t FRAME_BYTES = (4 * sizeof(uint32_t)) + (4 * sizeof(uint64_t));

    const SaveSchema &m_schema;
    const io::Codec &m_codec;
    internal::AllocatorState m_state;
    // Of every entry of the schema, by page number.
    std::vector<std::vector<internal::PageCopy>> m_copies;
    // Of every entry of the schema, buffers no page uses right now: of warm, or of
    // pages that went.
    std::vector<std::vector<internal::AlignedBytes>> m_spare;
    // Of every global value of the schema.
    std::vector<GlobalCopy> m_globalCopies;
    // Of every block of the schema, what its write function wrote.
    std::vector<internal::PageCopy> m_blockCopies;
    // Of every set of the schema, its area in the world, 0 for none.
    std::vector<uint32_t> m_setAreas;
    // The pages of m_state by number, and where m_state has each.
    std::vector<PagePlace> m_places;
    std::vector<uint32_t> m_numbers;
    // Of the pages of m_numbers, the entities left out.
    std::vector<internal::PageMask> m_dropped;
    // Where every entry of the schema is in the table of a save.
    std::vector<uint32_t> m_fileIndex;
    bool m_ready = false;
    bool m_prepared = false;
    // changedWords compares up to 2^31 ticks apart: half of that, well before
    // a write could be taken for an old one.
    static constexpr uint32_t MAX_TICKS_APART = uint32_t{1} << 30;
    // Whether m_copies is what the world of m_worldId held at the tick m_since.
    bool m_copied = false;
    uint64_t m_worldId = 0;
    uint32_t m_since = 0;
    // Of every entry of the schema, whether its column tracked changes then.
    std::vector<bool> m_tracked;
    size_t m_copiedBytes = 0;
    std::atomic<bool> m_writing{false};
  };

} // namespace sc::ecs

namespace sc::ecs::internal {

  // What only needs the header, given it from the start of a save of that size. A
  // save is input from outside, so whatever else is read from it is checked
  // against this first.
  [[nodiscard]] inline std::expected<SaveHeader, LoadError> checkSaveHeader(std::span<const std::byte> start,
                                                                            uint64_t fileBytes) {
    SaveHeader header{};
    if (start.size() < sizeof(header)) {
      return std::unexpected(LoadError::NotASave);
    }
    std::memcpy(&header, start.data(), sizeof(header));
    if (header.magic != SAVE_MAGIC) {
      return std::unexpected(LoadError::NotASave);
    }
    if (header.headerBytes < sizeof(header) || header.headerBytes > start.size() ||
        hashOf(start.subspan(HEADER_HASHED_FROM, static_cast<size_t>(header.headerBytes) - HEADER_HASHED_FROM)) !=
            header.headerHash) {
      return std::unexpected(LoadError::Damaged);
    }
    if (header.format != FORMAT_VERSION || header.indexBits != INDEX_BITS || header.pageBits != PAGE_BITS ||
        (header.flags & REQUIRED_FLAGS_MASK & ~KNOWN_REQUIRED_FLAGS) != 0) {
      return std::unexpected(LoadError::WrongFormat);
    }
    // Header, frames, blocks, meta block, in this order and nothing behind.
    if (header.fileBytes != fileBytes || header.metaOffset < header.headerBytes || header.metaOffset > fileBytes ||
        header.metaPacked != fileBytes - header.metaOffset || header.metaRaw > MAX_META_BYTES ||
        header.blocksOffset < header.headerBytes || header.blocksOffset > header.metaOffset ||
        header.blocksBytes != header.metaOffset - header.blocksOffset) {
      return std::unexpected(LoadError::Damaged);
    }
    return header;
  }

  [[nodiscard]] inline std::expected<SaveHeader, LoadError> readSaveHeader(std::span<const std::byte> image) {
    return checkSaveHeader(image, image.size());
  }

  // Whether what a head says fits the bytes behind it, the name and what is packed.
  [[nodiscard]] inline bool blockHeadFits(const BlockHead &head, uint64_t room) noexcept {
    return head.nameBytes <= room && head.packed <= room - head.nameBytes && head.raw <= MAX_BLOCK_BYTES;
  }

  struct BlockPlace {
    std::string_view name;
    BlockHead head;
    std::span<const std::byte> packed;
  };

  // Calls the function with every block until it returns false. False if the way
  // through them is damaged. What a block holds is not looked at.
  template<typename Function>
  [[nodiscard]] bool eachBlock(std::span<const std::byte> image, const SaveHeader &header, Function function) {
    std::span<const std::byte> left =
        image.subspan(static_cast<size_t>(header.blocksOffset), static_cast<size_t>(header.blocksBytes));
    while (!left.empty()) {
      BlockHead head{};
      if (left.size() < sizeof(head)) {
        return false;
      }
      std::memcpy(&head, left.data(), sizeof(head));
      if (!blockHeadFits(head, left.size() - sizeof(head))) {
        return false;
      }
      const auto nameBytes = static_cast<size_t>(head.nameBytes);
      if (hashOf(left.subspan(BLOCK_HASHED_FROM, sizeof(head) - BLOCK_HASHED_FROM + nameBytes)) != head.headHash) {
        return false;
      }
      const std::string_view name{reinterpret_cast<const char *>(left.data()) + sizeof(head), nameBytes};
      const std::span<const std::byte> packed =
          left.subspan(sizeof(head) + nameBytes, static_cast<size_t>(head.packed));
      if (!function(BlockPlace{.name = name, .head = head, .packed = packed})) {
        return true;
      }
      left = left.subspan(sizeof(head) + nameBytes + packed.size());
    }
    return true;
  }

  struct BlockAccess {
    // Unpacks the block and gives it to the function, which has to take all of it.
    // Whatever it throws but std::bad_alloc counts as damage.
    template<typename Read>
    [[nodiscard]] static std::expected<void, LoadFailure> read(const BlockPlace &block,
                                                               std::span<const io::Codec *const> codecs, Read &read) {
      const auto failed = [&](LoadError error) { return std::unexpected(LoadFailure{error, std::string{block.name}}); };
      if (hashOf(block.packed) != block.head.hash) {
        return failed(LoadError::Damaged);
      }
      const auto found =
          std::ranges::find_if(codecs, [&](const io::Codec *codec) { return codec->id() == block.head.codec; });
      if (found == codecs.end()) {
        return failed(LoadError::UnknownCodec);
      }
      const auto raw = static_cast<size_t>(block.head.raw);
      // Not touched before it is unpacked to: a size in a damaged file asks for
      // no memory that way.
      const auto bytes = std::make_unique_for_overwrite<std::byte[]>(raw);
      const std::span<std::byte> whole{bytes.get(), raw};
      if (raw != 0 && !(*found)->unpack(block.packed, whole)) {
        return failed(LoadError::Damaged);
      }
      SaveReader reader{whole, block.head.version};
      try {
        read(reader);
      } catch (const std::bad_alloc &) {
        throw;
      } catch (...) {
        return failed(LoadError::Damaged);
      }
      if (reader.failed() || reader.left() != 0) {
        LoadFailure failure{LoadError::Damaged, std::string{block.name}};
        failure.unread = reader.failed() ? 0 : reader.left();
        return std::unexpected(std::move(failure));
      }
      return {};
    }
  };

} // namespace sc::ecs::internal

namespace sc::ecs {

  // Reads one block of a save without loading the world, as for the menu of
  // saves, from the bytes of the file. Only the header and the blocks up to this
  // one are looked at. read(SaveReader &) gets all of it and has to take all of
  // it, as in loadWorld. True if it has run, false if the save has no such block.
  template<typename Read>
  [[nodiscard]] std::expected<bool, LoadFailure>
  readSaveBlock(std::span<const std::byte> image, std::string_view name, Read read,
                std::span<const io::Codec *const> codecs = io::builtInCodecs()) {
    static_assert(std::is_invocable_v<Read &, SaveReader &>);
    const auto header = internal::readSaveHeader(image);
    if (!header) {
      return std::unexpected(LoadFailure{header.error()});
    }
    try {
      std::optional<internal::BlockPlace> found;
      const bool whole = internal::eachBlock(image, *header, [&](const internal::BlockPlace &block) {
        if (block.name == name) {
          found = block;
          return false;
        }
        return true;
      });
      if (!whole) {
        return std::unexpected(LoadFailure{LoadError::Damaged});
      }
      if (!found) {
        return false;
      }
      if (auto done = internal::BlockAccess::read(*found, codecs, read); !done) {
        return std::unexpected(std::move(done.error()));
      }
      return true;
    } catch (const std::bad_alloc &) {
      return std::unexpected(LoadFailure{LoadError::OutOfMemory, std::string{name}});
    }
  }

  // The same from a file, for the menu of saves: reads the header and the heads of
  // the blocks up to this one, and this one, and jumps over everything else, so
  // what it takes does not grow with the world. The file is not checked behind
  // that, apart from its size. It blocks: on the background lane, not in a frame.
  template<typename Read>
  [[nodiscard]] std::expected<bool, LoadFailure>
  readSaveBlock(const std::filesystem::path &path, std::string_view name, Read read,
                std::span<const io::Codec *const> codecs = io::builtInCodecs()) {
    static_assert(std::is_invocable_v<Read &, SaveReader &>);
    std::error_code error;
    const uint64_t fileBytes = std::filesystem::file_size(path, error);
    std::ifstream file{path, std::ios::binary};
    if (error || !file) {
      return std::unexpected(LoadFailure{LoadError::CannotRead});
    }
    const auto readAt = [&](uint64_t offset, std::span<std::byte> to) {
      file.clear();
      file.seekg(static_cast<std::streamoff>(offset));
      file.read(reinterpret_cast<char *>(to.data()), static_cast<std::streamsize>(to.size()));
      return file.good();
    };
    try {
      std::vector<std::byte> bytes(sizeof(internal::SaveHeader));
      if (fileBytes < bytes.size()) {
        return std::unexpected(LoadFailure{LoadError::NotASave});
      }
      if (!readAt(0, bytes)) {
        return std::unexpected(LoadFailure{LoadError::CannotRead});
      }
      internal::SaveHeader start{};
      std::memcpy(&start, bytes.data(), sizeof(start));
      // Longer than known, by what the file has at most: checked in checkSaveHeader.
      if (start.magic == internal::SAVE_MAGIC && start.headerBytes > bytes.size() && start.headerBytes <= fileBytes) {
        bytes.resize(static_cast<size_t>(start.headerBytes));
        if (!readAt(0, bytes)) {
          return std::unexpected(LoadFailure{LoadError::CannotRead});
        }
      }
      const auto header = internal::checkSaveHeader(bytes, fileBytes);
      if (!header) {
        return std::unexpected(LoadFailure{header.error()});
      }

      uint64_t at = header->blocksOffset;
      const uint64_t end = at + header->blocksBytes;
      std::vector<std::byte> head;
      while (at != end) {
        internal::BlockHead fixed{};
        if (end - at < sizeof(fixed)) {
          return std::unexpected(LoadFailure{LoadError::Damaged});
        }
        const std::span<std::byte> fixedBytes{reinterpret_cast<std::byte *>(&fixed), sizeof(fixed)};
        if (!readAt(at, fixedBytes)) {
          return std::unexpected(LoadFailure{LoadError::CannotRead});
        }
        const uint64_t room = end - at - sizeof(fixed);
        if (!internal::blockHeadFits(fixed, room)) {
          return std::unexpected(LoadFailure{LoadError::Damaged});
        }
        const auto nameBytes = static_cast<size_t>(fixed.nameBytes);
        head.resize(sizeof(fixed) + nameBytes);
        std::memcpy(head.data(), &fixed, sizeof(fixed));
        if (!readAt(at + sizeof(fixed), std::span{head}.subspan(sizeof(fixed)))) {
          return std::unexpected(LoadFailure{LoadError::CannotRead});
        }
        if (internal::hashOf(std::span{head}.subspan(internal::BLOCK_HASHED_FROM)) != fixed.headHash) {
          return std::unexpected(LoadFailure{LoadError::Damaged});
        }
        const std::string_view found{reinterpret_cast<const char *>(head.data()) + sizeof(fixed), nameBytes};
        const uint64_t dataAt = at + sizeof(fixed) + nameBytes;
        if (found == name) {
          std::vector<std::byte> packed(static_cast<size_t>(fixed.packed));
          if (!readAt(dataAt, packed)) {
            return std::unexpected(LoadFailure{LoadError::CannotRead});
          }
          if (auto done = internal::BlockAccess::read(
                  internal::BlockPlace{.name = found, .head = fixed, .packed = packed}, codecs, read);
              !done) {
            return std::unexpected(std::move(done.error()));
          }
          return true;
        }
        at = dataAt + fixed.packed;
      }
      return false;
    } catch (const std::bad_alloc &) {
      return std::unexpected(LoadFailure{LoadError::OutOfMemory, std::string{name}});
    }
  }

  // Fills a world that has no entities and no components from a save, which is
  // input from outside: whatever is wrong with it comes back as a LoadError,
  // and what is checked is checked before anything is written for it. What a
  // save of bytes says inside a component is not checked: a bool that is not
  // 0 or 1 gets through. No hooks run, loaded components count as changed.
  // Global values the world has may stay: they are assigned, see
  // SaveSchema::global.
  //
  // The components are unpacked on the calling thread and at most helpers
  // threads of the pool. Throws std::logic_error for a world that was used.
  [[nodiscard]] inline std::expected<LoadReport, LoadFailure>
  loadWorld(World &world, const SaveSchema &schema, std::span<const std::byte> image,
            std::span<const io::Codec *const> codecs = io::builtInCodecs(), size_t helpers = SIZE_MAX) {
    using internal::PageMask;
    using Failed = std::unexpected<LoadFailure>;
    const auto codecOf = [&](uint32_t id) -> const io::Codec * {
      const auto found = std::ranges::find_if(codecs, [&](const io::Codec *codec) { return codec->id() == id; });
      return found != codecs.end() ? *found : nullptr;
    };
    if (std::ranges::any_of(world.columns(),
                            [](const internal::ColumnBase *column) { return column->hasComponents(); })) {
      throw std::logic_error("sc::ecs: loading into a world that has components");
    }

    const auto readHeader = internal::readSaveHeader(image);
    if (!readHeader) {
      return Failed{readHeader.error()};
    }
    const internal::SaveHeader &header = *readHeader;
    const std::span<const std::byte> metaBlock =
        image.subspan(static_cast<size_t>(header.metaOffset), static_cast<size_t>(header.metaPacked));
    if (internal::hashOf(metaBlock) != header.metaHash) {
      return Failed{LoadError::Damaged};
    }
    const io::Codec *const metaCodec = codecOf(header.metaCodec);
    if (metaCodec == nullptr) {
      return Failed{LoadError::UnknownCodec};
    }

    try {
      // No more memory than the block unpacks to is ever touched.
      const auto meta = std::make_unique_for_overwrite<std::byte[]>(static_cast<size_t>(header.metaRaw));
      const std::span<std::byte> metaBytes{meta.get(), static_cast<size_t>(header.metaRaw)};
      if (!metaCodec->unpack(metaBlock, metaBytes)) {
        return Failed{LoadError::Damaged};
      }
      // Each once. Globals and sets may be missing from a later build's save.
      std::array<std::optional<std::span<const std::byte>>, internal::SECTION_COUNT + 1> sections;
      for (internal::MetaReader all{metaBytes}; !all.done();) {
        uint32_t id = 0;
        uint32_t sectionFlags = 0;
        uint64_t sectionBytes = 0;
        std::span<const std::byte> bytes;
        if (!all.get(id) || !all.get(sectionFlags) || !all.get(sectionBytes) || !all.getBytes(bytes, sectionBytes)) {
          return Failed{LoadError::Damaged};
        }
        if (id == 0 || id > internal::SECTION_COUNT) {
          if ((sectionFlags & internal::SECTION_REQUIRED) != 0) {
            return Failed{LoadError::WrongFormat};
          }
          continue;
        }
        if (sections[id]) {
          return Failed{LoadError::Damaged};
        }
        sections[id] = bytes;
      }
      if (!sections[internal::SECTION_ALLOCATOR] || !sections[internal::SECTION_TABLE] ||
          !sections[internal::SECTION_FRAMES]) {
        return Failed{LoadError::Damaged};
      }
      // What the save says a name looks like; empty if it does not, or not readably,
      // as this only makes a message.
      const auto savedMembers = [&](std::string_view wanted) {
        std::vector<internal::DescribedMember> found;
        if (!sections[internal::SECTION_LAYOUT_MEMBERS]) {
          return found;
        }
        internal::MetaReader described{*sections[internal::SECTION_LAYOUT_MEMBERS]};
        while (!described.done()) {
          uint64_t nameSize = 0;
          std::string name;
          uint64_t count = 0;
          if (!described.get(nameSize) || !described.getString(name, nameSize) || !described.get(count)) {
            return std::vector<internal::DescribedMember>{};
          }
          std::vector<internal::DescribedMember> members;
          for (uint64_t i = 0; i < count; ++i) {
            internal::DescribedMember member{};
            uint64_t pathSize = 0;
            if (!described.get(pathSize) || !described.getString(member.path, pathSize) ||
                !described.get(member.offset) || !described.get(member.size) || !described.get(member.kind)) {
              return std::vector<internal::DescribedMember>{};
            }
            members.push_back(std::move(member));
          }
          if (name == wanted) {
            found = std::move(members);
          }
        }
        return found;
      };
      const auto mismatch = [&](const std::string &name, uint64_t saved, uint64_t expected,
                                std::span<const internal::DescribedMember> wanted) {
        LoadFailure failure{LoadError::ComponentMismatch, name};
        failure.savedHash = saved;
        failure.expectedHash = expected;
        failure.detail = internal::describeDifference(savedMembers(name), wanted);
        return Failed{std::move(failure)};
      };

      internal::MetaReader reader{*sections[internal::SECTION_ALLOCATOR]};

      internal::AllocatorState state;
      uint64_t pageCount = 0;
      uint64_t areaCount = 0;
      if (!reader.get(pageCount) || !reader.get(areaCount) || pageCount > internal::PAGE_COUNT ||
          !reader.getAll(state.pages, pageCount) || !reader.getAll(state.owners, pageCount) ||
          !reader.getAll(state.generations, pageCount * PAGE_SIZE) || areaCount > pageCount) {
        return Failed{LoadError::Damaged};
      }
      state.areas.resize(static_cast<size_t>(areaCount));
      for (internal::AllocatorState::Area &area: state.areas) {
        uint64_t free = 0;
        if (!reader.get(area.number) || !reader.get(area.cursor) || !reader.get(free) ||
            !reader.getAll(area.free, free)) {
          return Failed{LoadError::Damaged};
        }
      }

      if (!reader.done()) {
        return Failed{LoadError::Damaged};
      }
      reader = internal::MetaReader{*sections[internal::SECTION_TABLE]};

      // What every component of the table is in this build; null for one that
      // is dropped.
      uint64_t tableSize = 0;
      if (!reader.get(tableSize)) {
        return Failed{LoadError::Damaged};
      }
      struct TableItem {
        const internal::SavedColumn *entry;
        const internal::Migration *migration;
        uint32_t version;
        // How the save holds it, and of bytes, how many per component.
        bool savedAsBytes;
        uint64_t valueBytes;
      };
      std::vector<TableItem> table;
      for (uint64_t i = 0; i < tableSize; ++i) {
        uint64_t nameSize = 0;
        std::string name;
        uint32_t version = 0;
        uint32_t kind = 0;
        uint64_t valueBytes = 0;
        uint64_t layoutHash = 0;
        if (!reader.get(nameSize) || !reader.getString(name, nameSize) || !reader.get(version) || !reader.get(kind) ||
            !reader.get(valueBytes) || !reader.get(layoutHash) || kind > internal::KIND_CUSTOM) {
          return Failed{LoadError::Damaged};
        }
        const std::string &current = schema.currentName(name);
        const internal::SavedColumn *const entry = schema.findName(current);
        if (entry == nullptr && !schema.m_dropped.contains(current)) {
          return Failed{std::in_place, LoadError::UnknownComponent, name};
        }
        // Its pages would be loaded twice: one name and an alias of it, or forged.
        if (entry != nullptr && std::ranges::contains(table, entry, &TableItem::entry)) {
          return Failed{std::in_place, LoadError::Damaged, name};
        }
        const internal::Migration *migration = nullptr;
        if (entry != nullptr) {
          const bool savedAsBytes = kind == internal::KIND_BYTES;
          if (!entry->custom && !savedAsBytes) {
            return Failed{std::in_place, LoadError::ComponentMismatch, name};
          }
          if (entry->custom) {
            // Its read function knows the older ones, and those saved as bytes
            // are older: of the same version it would take them for its own.
            if (version > entry->version || (savedAsBytes && version == entry->version)) {
              return Failed{std::in_place, LoadError::ComponentMismatch, name};
            }
            if (version == entry->version && entry->layoutHash != 0 && layoutHash != 0 &&
                entry->layoutHash != layoutHash && !std::ranges::contains(entry->acceptedHashes, layoutHash)) {
              return mismatch(name, layoutHash, entry->layoutHash, {});
            }
          } else if (entry->version != version || entry->valueBytes() != valueBytes) {
            const auto found = std::ranges::find_if(entry->migrations, [&](const internal::Migration &each) {
              return each.from == version && each.oldBytes == valueBytes;
            });
            if (found == entry->migrations.end()) {
              return Failed{std::in_place, LoadError::ComponentMismatch, name};
            }
            if (layoutHash != 0 && found->oldReflectHash != 0 && layoutHash != found->oldReflectHash &&
                layoutHash != found->oldPlainHash && !std::ranges::contains(entry->acceptedHashes, layoutHash)) {
              return mismatch(name, layoutHash, found->oldReflectHash, found->oldMembers);
            }
            migration = &*found;
          } else if (entry->layoutHash != 0 && layoutHash != 0 && entry->layoutHash != layoutHash &&
                     !std::ranges::contains(entry->acceptedHashes, layoutHash)) {
            return mismatch(name, layoutHash, entry->layoutHash, entry->layoutMembers);
          }
        }
        table.push_back({.entry = entry,
                         .migration = migration,
                         .version = version,
                         .savedAsBytes = kind == internal::KIND_BYTES,
                         .valueBytes = valueBytes});
      }

      if (!world.restoreEntities(state)) {
        return Failed{LoadError::Damaged};
      }

      // The living entities of every page, which alone may have components.
      std::vector<std::pair<uint32_t, PageMask>> living(state.pages.size());
      for (size_t i = 0; i < living.size(); ++i) {
        living[i].first = state.pages[i];
        living[i].second.fill(~uint64_t{0});
      }
      std::ranges::sort(living, {}, [](const auto &each) { return each.first; });
      const auto livingOf = [&](uint32_t number) -> PageMask * {
        const auto found = std::ranges::lower_bound(living, number, {}, [](const auto &each) { return each.first; });
        return found != living.end() && found->first == number ? &found->second : nullptr;
      };
      for (const internal::AllocatorState::Area &area: state.areas) {
        // The indices of a page mostly come together.
        uint32_t lastPage = ~uint32_t{0};
        PageMask *mask = nullptr;
        for (const uint32_t index: area.free) {
          if (index >> PAGE_BITS != lastPage) {
            lastPage = index >> PAGE_BITS;
            mask = livingOf(lastPage);
          }
          const uint32_t slot = index & (PAGE_SIZE - 1);
          (*mask)[slot / 64] &= ~(uint64_t{1} << (slot % 64));
        }
      }

      struct Frame {
        const internal::SavedColumn *entry;
        const internal::Migration *migration;
        const io::Codec *codec;
        uint32_t number;
        uint32_t version;
        std::optional<uint64_t> savedBytes;
        uint64_t offset;
        uint64_t packed;
        uint64_t raw;
        uint64_t hash;
        PageMask mask;
      };
      if (!reader.done()) {
        return Failed{LoadError::Damaged};
      }
      reader = internal::MetaReader{*sections[internal::SECTION_FRAMES]};

      uint64_t frameCount = 0;
      if (!reader.get(frameCount)) {
        return Failed{LoadError::Damaged};
      }
      std::vector<Frame> frames;
      std::vector<size_t> perEntry(table.size(), 0);
      uint64_t lastKey = 0;
      for (uint64_t i = 0; i < frameCount; ++i) {
        uint32_t component = 0;
        uint32_t number = 0;
        uint32_t codecId = 0;
        uint32_t flags = 0;
        Frame frame{};
        if (!reader.get(component) || !reader.get(number) || !reader.get(codecId) || !reader.get(flags) ||
            !reader.get(frame.offset) || !reader.get(frame.packed) || !reader.get(frame.raw) ||
            !reader.get(frame.hash) || (flags & ~uint32_t{internal::FRAME_FULL}) != 0) {
          return Failed{LoadError::Damaged};
        }
        if ((flags & internal::FRAME_FULL) != 0) {
          frame.mask.fill(~uint64_t{0});
        } else {
          for (uint64_t &word: frame.mask) {
            if (!reader.get(word)) {
              return Failed{LoadError::Damaged};
            }
          }
        }
        // By component and page, each once: a page loaded twice would be
        // counted twice.
        const uint64_t key = (uint64_t{component} << 32) | number;
        const uint32_t count = internal::countMask(frame.mask);
        if (component >= table.size() || (i != 0 && key <= lastKey) || count == 0) {
          return Failed{LoadError::Damaged};
        }
        lastKey = key;
        const PageMask *const allowed = livingOf(number);
        if (allowed == nullptr) {
          return Failed{LoadError::Damaged};
        }
        for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
          if ((frame.mask[word] & ~(*allowed)[word]) != 0) {
            return Failed{LoadError::Damaged};
          }
        }
        // Within what is there for frames, without an overflow on the way.
        if (frame.offset < header.headerBytes || frame.offset > header.blocksOffset ||
            frame.packed > header.blocksOffset - frame.offset) {
          return Failed{LoadError::Damaged};
        }
        const TableItem &item = table[component];
        if (item.entry == nullptr) {
          continue;
        }
        const internal::SavedColumn *const entry = item.entry;
        if (entry->custom) {
          if (frame.raw > internal::MAX_CUSTOM_FRAME_BYTES ||
              (item.savedAsBytes && frame.raw != uint64_t{count} * item.valueBytes)) {
            return Failed{LoadError::Damaged};
          }
        } else if (frame.raw !=
                   uint64_t{count} * (item.migration != nullptr ? item.migration->oldBytes : entry->valueBytes())) {
          return Failed{LoadError::Damaged};
        }
        frame.entry = entry;
        frame.migration = item.migration;
        frame.version = item.version;
        if (item.savedAsBytes) {
          frame.savedBytes = item.valueBytes;
        }
        frame.codec = codecOf(codecId);
        if (frame.codec == nullptr) {
          return Failed{LoadError::UnknownCodec};
        }
        frame.number = number;
        perEntry[component] += count;
        frames.push_back(frame);
      }

      // Each once, or a value could be read twice.
      if (!reader.done()) {
        return Failed{LoadError::Damaged};
      }
      reader = internal::MetaReader{sections[internal::SECTION_GLOBALS].value_or(std::span<const std::byte>{})};

      // The layouts of a later section first, for the loop below.
      std::vector<std::pair<std::string, uint64_t>> globalLayouts;
      if (sections[internal::SECTION_GLOBAL_LAYOUTS]) {
        internal::MetaReader layouts{*sections[internal::SECTION_GLOBAL_LAYOUTS]};
        uint64_t count = 0;
        if (!layouts.get(count)) {
          return Failed{LoadError::Damaged};
        }
        for (uint64_t i = 0; i < count; ++i) {
          uint64_t nameSize = 0;
          std::string name;
          uint64_t hash = 0;
          if (!layouts.get(nameSize) || !layouts.getString(name, nameSize) || !layouts.get(hash)) {
            return Failed{LoadError::Damaged};
          }
          globalLayouts.emplace_back(std::move(name), hash);
        }
        if (!layouts.done()) {
          return Failed{LoadError::Damaged};
        }
      }

      uint64_t globalCount = 0;
      if (sections[internal::SECTION_GLOBALS] && !reader.get(globalCount)) {
        return Failed{LoadError::Damaged};
      }
      std::vector<const internal::SavedGlobal *> globalsSeen;
      for (uint64_t i = 0; i < globalCount; ++i) {
        uint64_t nameSize = 0;
        std::string name;
        uint32_t version = 0;
        uint64_t rawBytes = 0;
        std::span<const std::byte> raw;
        if (!reader.get(nameSize) || !reader.getString(name, nameSize) || !reader.get(version) ||
            !reader.get(rawBytes) || !reader.getBytes(raw, rawBytes)) {
          return Failed{LoadError::Damaged};
        }
        const std::string &current = schema.currentName(name);
        const internal::SavedGlobal *const global = schema.findGlobal(current);
        if (global == nullptr) {
          if (!schema.m_dropped.contains(current)) {
            return Failed{std::in_place, LoadError::UnknownComponent, name};
          }
          continue;
        }
        if (std::ranges::contains(globalsSeen, global)) {
          return Failed{std::in_place, LoadError::Damaged, name};
        }
        globalsSeen.push_back(global);
        const bool asBytes = global->valueBytes != 0;
        if (version > global->version || (asBytes && (version != global->version || rawBytes != global->valueBytes))) {
          return Failed{std::in_place, LoadError::ComponentMismatch, name};
        }
        if (asBytes && global->layoutHash != 0) {
          const auto layout = std::ranges::find(globalLayouts, name,
                                                [](const auto &each) -> const std::string & { return each.first; });
          if (layout != globalLayouts.end() && layout->second != global->layoutHash &&
              !std::ranges::contains(global->acceptedHashes, layout->second)) {
            return mismatch(name, layout->second, global->layoutHash, global->layoutMembers);
          }
        }
        try {
          if (!global->load(world, raw, version)) {
            return Failed{std::in_place, LoadError::Damaged, name};
          }
        } catch (const std::bad_alloc &) {
          throw;
        } catch (...) {
          return Failed{std::in_place, LoadError::Damaged, name};
        }
      }

      // In an area of the state, each once: the areas the entities lie in, and
      // past the common one, which belongs to no set.
      if (!reader.done()) {
        return Failed{LoadError::Damaged};
      }
      reader = internal::MetaReader{sections[internal::SECTION_SETS].value_or(std::span<const std::byte>{})};

      uint64_t setCount = 0;
      if (sections[internal::SECTION_SETS] && !reader.get(setCount)) {
        return Failed{LoadError::Damaged};
      }
      std::vector<std::pair<size_t, uint32_t>> setAreas;
      for (uint64_t i = 0; i < setCount; ++i) {
        uint64_t nameSize = 0;
        std::string name;
        uint32_t area = 0;
        if (!reader.get(nameSize) || !reader.getString(name, nameSize) || !reader.get(area)) {
          return Failed{LoadError::Damaged};
        }
        const auto found = std::ranges::lower_bound(state.areas, area, {}, &internal::AllocatorState::Area::number);
        if (found == state.areas.end() || found->number != area || area < internal::EntityAllocator::FIRST_AREA) {
          return Failed{std::in_place, LoadError::Damaged, name};
        }
        const auto set = std::ranges::find(schema.m_sets, schema.currentName(name), &SaveSchema::NamedSet::name);
        if (set == schema.m_sets.end()) {
          continue;
        }
        if (std::ranges::contains(setAreas, set->index, [](const auto &each) { return each.first; }) ||
            std::ranges::contains(setAreas, area, [](const auto &each) { return each.second; })) {
          return Failed{std::in_place, LoadError::Damaged, name};
        }
        setAreas.emplace_back(set->index, area);
      }
      for (const auto &[set, area]: setAreas) {
        world.restoreSetArea(set, area);
      }
      if (!reader.done()) {
        return Failed{LoadError::Damaged};
      }

      // Made here, and moved to huge pages at once if they will be, by what
      // they hold in the end: not one thread after the other on the way.
      for (size_t i = 0; i < table.size(); ++i) {
        if (table[i].entry != nullptr) {
          static_cast<void>(table[i].entry->column(world));
          table[i].entry->expect(world, perEntry[i]);
        }
      }

      std::atomic<int> failure{-1};
      // Written by the one thread that set failure, read after the loop.
      const internal::SavedColumn *failedEntry = nullptr;
      std::mutex failedReadMutex;
      std::optional<std::pair<uint32_t, uint64_t>> failedRead;
      const auto fail = [&](LoadError error, const internal::SavedColumn *entry) {
        int none = -1;
        if (failure.compare_exchange_strong(none, static_cast<int>(error), std::memory_order_relaxed)) {
          failedEntry = entry;
        }
      };
      threading::parallelFor(frames.size(), 1, helpers, [&](size_t first, size_t last) {
        std::vector<std::byte> unpacked;
        for (size_t i = first; i < last; ++i) {
          if (failure.load(std::memory_order_relaxed) != -1) {
            return;
          }
          const Frame &frame = frames[i];
          const std::span<const std::byte> block =
              image.subspan(static_cast<size_t>(frame.offset), static_cast<size_t>(frame.packed));
          if (internal::hashOf(block) != frame.hash) {
            fail(LoadError::Damaged, frame.entry);
            return;
          }
          const auto raw = static_cast<size_t>(frame.raw);
          const auto valueBytes = static_cast<size_t>(frame.entry->valueBytes());
          const bool full = internal::isFull(frame.mask);
          if (frame.entry->custom) {
            // Its own buffer, not touched before it is unpacked to: a size in
            // a damaged file asks for no memory that way.
            bool started = false;
            try {
              const auto bytes = std::make_unique_for_overwrite<std::byte[]>(raw);
              const std::span<std::byte> whole{bytes.get(), raw};
              if (raw != 0 && !frame.codec->unpack(block, whole)) {
                fail(LoadError::Damaged, frame.entry);
                return;
              }
              auto *const values = static_cast<std::byte *>(frame.entry->startLoad(world, frame.number, frame.mask));
              started = true;
              const std::optional<internal::ReadFailure> wrong =
                  frame.entry->loadCustom(values, frame.mask, whole, frame.version, frame.savedBytes);
              if (wrong) {
                frame.entry->abandonLoad(world, frame.number, frame.mask);
                fail(LoadError::Damaged, frame.entry);
                // Whoever failed first says where; any of them is a place to look.
                const std::scoped_lock lock{failedReadMutex};
                if (!failedRead && wrong->slot != PAGE_SIZE) {
                  failedRead = {(frame.number << PAGE_BITS) + wrong->slot, wrong->unread};
                }
                return;
              }
              frame.entry->finishLoad(world, frame.number, frame.mask);
            } catch (const std::bad_alloc &) {
              if (started) {
                frame.entry->abandonLoad(world, frame.number, frame.mask);
              }
              fail(LoadError::OutOfMemory, frame.entry);
              return;
            } catch (...) {
              if (started) {
                frame.entry->abandonLoad(world, frame.number, frame.mask);
              }
              fail(LoadError::Damaged, frame.entry);
              return;
            }
            continue;
          }
          const bool direct = full && frame.migration == nullptr;
          bool started = false;
          try {
            if (!direct && raw != 0) {
              unpacked.resize(raw);
              if (!frame.codec->unpack(block, unpacked)) {
                fail(LoadError::Damaged, frame.entry);
                return;
              }
            }
            auto *const values = static_cast<std::byte *>(frame.entry->startLoad(world, frame.number, frame.mask));
            started = true;
            if (direct && raw != 0) {
              // Right into the column, with no buffer on the way.
              if (!frame.codec->unpack(block, {values, raw})) {
                frame.entry->abandonLoad(world, frame.number, frame.mask);
                fail(LoadError::Damaged, frame.entry);
                return;
              }
            } else if (raw != 0) {
              const std::byte *from = unpacked.data();
              for (uint32_t word = 0; word < internal::PAGE_WORDS; ++word) {
                for (uint64_t bits = frame.mask[word]; bits != 0; bits &= bits - 1) {
                  const size_t slot = (size_t{word} * 64) + static_cast<size_t>(std::countr_zero(bits));
                  if (frame.migration != nullptr) {
                    frame.migration->convert(values + (slot * valueBytes), from);
                    from += static_cast<size_t>(frame.migration->oldBytes);
                  } else {
                    std::memcpy(values + (slot * valueBytes), from, valueBytes);
                    from += valueBytes;
                  }
                }
              }
            }
            frame.entry->finishLoad(world, frame.number, frame.mask);
          } catch (const std::bad_alloc &) {
            if (started) {
              frame.entry->abandonLoad(world, frame.number, frame.mask);
            }
            fail(LoadError::OutOfMemory, frame.entry);
            return;
          } catch (...) {
            // Of a migration; what it made is trivially destructible.
            if (started) {
              frame.entry->abandonLoad(world, frame.number, frame.mask);
            }
            fail(LoadError::Damaged, frame.entry);
            return;
          }
        }
      });
      if (const int failed = failure.load(std::memory_order_relaxed); failed != -1) {
        LoadFailure result{static_cast<LoadError>(failed), failedEntry != nullptr ? failedEntry->name : ""};
        if (failedRead) {
          result.index = failedRead->first;
          result.unread = failedRead->second;
        }
        return Failed{std::move(result)};
      }

      // Last: their read functions may use the world.
      std::optional<LoadFailure> blockFailure;
      std::vector<const internal::SavedBlock *> blocksSeen;
      LoadReport report;
      const bool whole = internal::eachBlock(image, header, [&](const internal::BlockPlace &block) {
        const std::string saved{block.name};
        const std::string &current = schema.currentName(saved);
        const auto known = std::ranges::find(schema.m_blocks, current, &internal::SavedBlock::name);
        if (known == schema.m_blocks.end()) {
          if (!schema.m_dropped.contains(current)) {
            report.unusedBlocks.emplace_back(block.name);
          }
          return true;
        }
        if (!known->read) {
          return true;
        }
        if (std::ranges::contains(blocksSeen, &*known)) {
          blockFailure = LoadFailure{LoadError::Damaged, known->name};
        } else if (block.head.version > known->version) {
          blockFailure = LoadFailure{LoadError::ComponentMismatch, known->name};
        } else if (auto done = internal::BlockAccess::read(block, codecs, known->read); !done) {
          blockFailure = std::move(done.error());
        }
        blocksSeen.push_back(&*known);
        return !blockFailure;
      });
      if (blockFailure) {
        return Failed{std::move(*blockFailure)};
      }
      if (!whole) {
        return Failed{LoadError::Damaged};
      }
      for (const internal::SavedBlock &block: schema.m_blocks) {
        if (block.read && !std::ranges::contains(blocksSeen, &block)) {
          report.missingBlocks.push_back(block.name);
        }
      }
      return report;
    } catch (const std::bad_alloc &) {
      return Failed{LoadError::OutOfMemory};
    }
  }

  // For the functions of SaveSchema::custom and global, of a component or value
  // with a handle: writes what brings the resource back, its key, which must be
  // trivially copyable, as h64 is. An empty handle stays empty.
  //
  //   schema.custom<Material>("game/material", 1,
  //       [&](const Material &material, SaveWriter &writer) { putResource(writer, textures, material.texture); },
  //       [&](SaveReader &reader) { return Material{getResource(reader, textures)}; });
  //
  // A key of a save is input from outside like everything else in it: the
  // loader of the cache gets to see any key.
  template<typename T, typename Key, typename Hash>
  void putResource(SaveWriter &writer, const ResourceCache<T, Key, Hash> &cache, const ResourceHandle<T> &handle) {
    static_assert(std::is_trivially_copyable_v<Key> && std::is_default_constructible_v<Key>,
                  "sc::ecs: a key is saved as bytes");
    writer.put<uint8_t>(handle ? 1 : 0);
    if (handle) {
      writer.put(cache.keyOf(handle));
    }
  }

  // Binds the key putResource wrote: the resource loads on the background lane
  // with the loader of the cache, and a system asks ready() as ever. Any thread
  // may do this, as a read function may run on several.
  template<typename T, typename Key, typename Hash>
  [[nodiscard]] ResourceHandle<T> getResource(SaveReader &reader, const ResourceCache<T, Key, Hash> &cache) {
    if (reader.get<uint8_t>() == 0) {
      return {};
    }
    const Key key = reader.get<Key>();
    return reader.failed() ? ResourceHandle<T>{} : cache.bind(key);
  }

  // Names InheritsFrom in the schema. An entity whose prefab is left out of a save
  // loses it and keeps its entity. The prefabs themselves are entities like any
  // other, to be saved with their components, or made anew and named with set and
  // the handles a game keeps. Only what an entity has of its own stays with it.
  inline void saveInherits(SaveSchema &schema, const std::string &name, uint32_t version) {
    schema.bytes<InheritsFrom>(name, version).skipIfGone([](const InheritsFrom &link) { return link.prefab; });
  }

  // Names both sides of relate<Kind> in the schema, as name/relation and
  // name/related. A source whose target is left out of a save keeps its entity
  // and loses the relation, whatever the cascade says: nothing of destroy runs
  // for what is left out, and which entities are missing can still be read off
  // the schema. A source left out is taken out of the list of its target. Call
  // relate on the loaded world as well, before or after loadWorld.
  template<typename Kind>
  void saveRelation(SaveSchema &schema, const std::string &name, uint32_t version) {
    schema.bytes<Relation<Kind>>(name + "/relation", version).skipIfGone([](const Relation<Kind> &relation) {
      return relation.target;
    });
    schema.custom<Related<Kind>>(
        name + "/related", version,
        [](const Related<Kind> &related, SaveWriter &writer) { writer.putEntities(related.sources); },
        [](SaveReader &reader) { return Related<Kind>{reader.getEntities()}; });
  }

} // namespace sc::ecs
