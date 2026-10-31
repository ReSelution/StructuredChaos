#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

// zstd and lz4 are only included in codec.cpp, so that their macros stay out
// of everything that includes this.

namespace sc::io {

  // Packs and unpacks blocks of bytes. Every block stands on its own, so
  // blocks can be handled on different threads and in any order.
  //
  // pack and unpack may be called from several threads at the same time. A
  // codec keeps nothing between calls: a new zstd context for every block of
  // 164 KiB took the same time as one kept per thread, on 1 and 16 threads,
  // with glibc malloc and mimalloc (1M components of 40 bytes on a Ryzen 7
  // 5800X, 16 threads: packing 7.7 ms either way, unpacking 3.6 and 3.7 ms).
  class Codec {
  public:
    // What is stored next to a block, to find the codec that unpacks it. An
    // id stays with its format for good. Those below FIRST_CUSTOM_CODEC_ID are
    // for the codecs of this library.
    [[nodiscard]] virtual uint32_t id() const noexcept = 0;

    // How many bytes pack may need for a block of raw bytes. Throws
    // std::length_error for a block the codec cannot take.
    [[nodiscard]] virtual size_t maxPacked(size_t raw) const = 0;

    // Packs raw into out, which has at least maxPacked(raw.size()) bytes, and
    // returns how many it wrote. Throws std::length_error for a smaller out
    // or a block the codec cannot take.
    [[nodiscard]] virtual size_t pack(std::span<const std::byte> raw, std::span<std::byte> out) const = 0;

    // Unpacks into out, which is the size of the raw block. packed is input
    // from outside: anything may be in it. False unless exactly out.size()
    // bytes came out; out may have been written then all the same. Nothing is
    // written past out, so a block cannot grow beyond what the caller allows.
    // A true is no proof that the bytes are the ones packed, not every format
    // notices a changed byte: the caller keeps a checksum.
    [[nodiscard]] virtual bool unpack(std::span<const std::byte> packed, std::span<std::byte> out) const = 0;

  protected:
    Codec() = default;
    Codec(const Codec &) = default;
    Codec &operator=(const Codec &) = default;
    ~Codec() = default;
  };

  inline constexpr uint32_t NONE_CODEC_ID = 0;
  inline constexpr uint32_t ZSTD_CODEC_ID = 1;
  inline constexpr uint32_t LZ4_CODEC_ID = 2;
  inline constexpr uint32_t FIRST_CUSTOM_CODEC_ID = 256;

  // Copies the bytes: for blocks that do not get smaller, and always there.
  [[nodiscard]] const Codec &noneCodec() noexcept;

  // zstd at level 1. Null if built with -Dzstd_codec=false. Level 3 took a
  // third longer on 40-byte transforms and got no smaller, and level -1 saved
  // 11 % of the time, so no other level is offered.
  [[nodiscard]] const Codec *zstdCodec() noexcept;

  // LZ4: on the same transforms 2.3 times the speed of zstd when packing and
  // 1.25 times when unpacking on 16 threads, for a block 2.66 instead of 4.14
  // times smaller. Null if built with -Dlz4_codec=false.
  [[nodiscard]] const Codec *lz4Codec() noexcept;

  // zstd if the build has it, else LZ4, else noneCodec.
  [[nodiscard]] const Codec &defaultCodec() noexcept;

  // Every codec of this build.
  [[nodiscard]] std::span<const Codec *const> builtInCodecs() noexcept;

} // namespace sc::io
