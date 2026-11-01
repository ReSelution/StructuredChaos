#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "sc/ecs/save.hpp"
#include "sc/io/codec.hpp"

// Makes every checksum of a save without a codec right again, whatever was done to
// it. A byte changed in a save otherwise ends at the first checksum: for what is
// behind them, a test or a fuzzer changes bytes and then repairs. What cannot be
// walked any more stays as it is, which then ends at a checksum after all.
namespace sc::ecs::test {

  namespace detail {

    template<typename T>
    bool read(std::span<const std::byte> bytes, size_t at, T &value) {
      if (at > bytes.size() || bytes.size() - at < sizeof(T)) {
        return false;
      }
      std::memcpy(&value, bytes.data() + at, sizeof(T));
      return true;
    }

    // The checksums in the frames section, of the frames they name.
    inline void repairFrames(std::span<std::byte> image, std::span<std::byte> frames) {
      uint64_t count = 0;
      if (!read<uint64_t>(frames, 0, count)) {
        return;
      }
      size_t at = sizeof(uint64_t);
      constexpr size_t FIXED = (4 * sizeof(uint32_t)) + (4 * sizeof(uint64_t));
      for (uint64_t i = 0; i < count && at + FIXED <= frames.size(); ++i) {
        uint32_t flags = 0;
        uint64_t offset = 0;
        uint64_t packed = 0;
        if (!read(frames, at + 12, flags) || !read(frames, at + 16, offset) || !read(frames, at + 24, packed)) {
          return;
        }
        if (offset <= image.size() && packed <= image.size() - offset) {
          const uint64_t hash =
              internal::hashOf(image.subspan(static_cast<size_t>(offset), static_cast<size_t>(packed)));
          std::memcpy(frames.data() + at + 40, &hash, sizeof(hash));
        }
        at += FIXED + ((flags & internal::FRAME_FULL) != 0 ? 0 : sizeof(internal::PageMask));
      }
    }

    inline void repairBlocks(std::span<std::byte> image, const internal::SaveHeader &header) {
      size_t at = static_cast<size_t>(header.blocksOffset);
      const size_t end = at + static_cast<size_t>(header.blocksBytes);
      while (at < end && end - at >= sizeof(internal::BlockHead)) {
        internal::BlockHead head{};
        std::memcpy(&head, image.data() + at, sizeof(head));
        const size_t room = end - at - sizeof(head);
        if (head.nameBytes > room || head.packed > room - head.nameBytes) {
          return;
        }
        const auto nameBytes = static_cast<size_t>(head.nameBytes);
        const auto packed = static_cast<size_t>(head.packed);
        head.hash = internal::hashOf(image.subspan(at + sizeof(head) + nameBytes, packed));
        std::memcpy(image.data() + at, &head, sizeof(head));
        head.headHash = internal::hashOf(
            image.subspan(at + internal::BLOCK_HASHED_FROM, sizeof(head) - internal::BLOCK_HASHED_FROM + nameBytes));
        std::memcpy(image.data() + at, &head, sizeof(head));
        at += sizeof(head) + nameBytes + packed;
      }
    }

  } // namespace detail

  inline void repairChecksums(std::span<std::byte> image) {
    internal::SaveHeader header{};
    if (image.size() < sizeof(header)) {
      return;
    }
    std::memcpy(&header, image.data(), sizeof(header));
    if (header.headerBytes < sizeof(header) || header.headerBytes > image.size()) {
      header.headerBytes = sizeof(header);
    }
    if (header.metaOffset <= image.size() && header.metaCodec == io::NONE_CODEC_ID) {
      const std::span<std::byte> meta = image.subspan(static_cast<size_t>(header.metaOffset));
      header.metaPacked = meta.size();
      header.metaRaw = meta.size();
      size_t at = 0;
      while (at + 16 <= meta.size()) {
        uint32_t id = 0;
        uint64_t bytes = 0;
        std::memcpy(&id, meta.data() + at, sizeof(id));
        std::memcpy(&bytes, meta.data() + at + 8, sizeof(bytes));
        if (bytes > meta.size() - at - 16) {
          break;
        }
        if (id == internal::SECTION_FRAMES) {
          detail::repairFrames(image, meta.subspan(at + 16, static_cast<size_t>(bytes)));
        }
        at += 16 + static_cast<size_t>(bytes);
      }
      header.metaHash = internal::hashOf(meta);
    }
    header.fileBytes = image.size();
    if (header.blocksOffset <= header.metaOffset && header.metaOffset <= image.size()) {
      header.blocksBytes = header.metaOffset - header.blocksOffset;
      detail::repairBlocks(image, header);
    }
    std::memcpy(image.data(), &header, sizeof(header));
    header.headerHash = internal::hashOf(image.subspan(internal::HEADER_HASHED_FROM,
                                                       static_cast<size_t>(header.headerBytes) - internal::HEADER_HASHED_FROM));
    std::memcpy(image.data(), &header, sizeof(header));
  }

  // What a fuzzer and a test load a save with.
  struct FuzzPosition {
    float x;
    float y;
  };
  struct FuzzLink {
    Entity entity;
  };
  struct FuzzTag {};
  struct FuzzClock {
    double seconds;
  };
  struct FuzzKind {};

  inline SaveSchema fuzzSchema() {
    SaveSchema schema;
    schema.reflect<FuzzPosition>("fuzz/position", 1);
    schema.reflect<FuzzLink>("fuzz/link", 1);
    schema.reflect<FuzzTag>("fuzz/tag", 1);
    schema.custom<std::vector<Entity>>(
        "fuzz/list", 1,
        [](const std::vector<Entity> &list, SaveWriter &writer) {
          writer.putEntities(list);
          writer.putString("text");
        },
        [](SaveReader &reader) {
          std::vector<Entity> list = reader.getEntities();
          static_cast<void>(reader.getString());
          return list;
        });
    schema.global<FuzzClock>("fuzz/clock", 1);
    schema.set<FuzzPosition, FuzzLink>("fuzz/set");
    saveRelation<FuzzKind>(schema, "fuzz/kind", 1);
    schema.block(
        "fuzz/block", 1,
        [](SaveWriter &writer) {
          writer.putString("block");
          writer.put<uint32_t>(7);
        },
        [](SaveReader &reader) {
          static_cast<void>(reader.getString());
          static_cast<void>(reader.get<uint32_t>());
        });
    return schema;
  }

  inline std::vector<std::byte> fuzzSeed() {
    const SaveSchema schema = fuzzSchema();
    World world;
    relate<FuzzKind>(world, Cascade::Orphan);
    std::vector<Entity> entities;
    for (uint32_t i = 0; i < PAGE_SIZE + 200; ++i) {
      const Entity entity = i % 3 == 0 ? world.create<FuzzPosition, FuzzLink>() : world.create();
      world.emplace<FuzzPosition>(entity, static_cast<float>(i), 1.0f);
      if (i % 3 == 0) {
        world.emplace<FuzzLink>(entity, entities.empty() ? entity : entities.back());
      }
      if (i % 64 == 0) {
        world.emplace<FuzzTag>(entity);
      }
      if (i % 100 == 0) {
        world.emplace<std::vector<Entity>>(entity, std::vector<Entity>(3, entity));
      }
      if (i % 7 == 1) {
        world.emplace<Relation<FuzzKind>>(entity, entities[0]);
      }
      entities.push_back(entity);
    }
    for (uint32_t i = 5; i < 100; i += 9) {
      world.destroy(entities[i]);
    }
    world.setGlobal<FuzzClock>(1.5);
    WorldSaver saver{schema, io::noneCodec()};
    if (!saver.snapshot(world)) {
      return {};
    }
    std::vector<std::byte> image(saver.maxImageBytes());
    image.resize(saver.writeTo(image));
    return image;
  }

  // Loads it and goes through what came of it, for a sanitizer to look at. Whether it
  // loads is not the point.
  inline void loadAndWalk(std::span<const std::byte> image) {
    static const SaveSchema schema = fuzzSchema();
    World world;
    relate<FuzzKind>(world, Cascade::Orphan);
    const auto loaded = loadWorld(world, schema, image, io::builtInCodecs(), 0);
    static_cast<void>(readSaveBlock(image, "fuzz/block", [](SaveReader &reader) { reader.skip(reader.left()); }));
    if (!loaded) {
      return;
    }
    float sum = 0.0f;
    world.each<FuzzPosition>([&](Entity entity, const FuzzPosition &position) {
      sum += position.x;
      if (world.valid(entity) && world.contains<FuzzLink>(entity)) {
        sum += static_cast<float>(world.valid(world.get<FuzzLink>(entity).entity));
      }
    });
    world.each<std::vector<Entity>>([&](const std::vector<Entity> &list) { sum += static_cast<float>(list.size()); });
    const volatile float kept = sum;
    static_cast<void>(kept);
    static_cast<void>(world.create());
  }

} // namespace sc::ecs::test
