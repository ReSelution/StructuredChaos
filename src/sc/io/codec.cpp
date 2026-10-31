#include "sc/io/codec.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

#include "sc/config/config.h"

#ifdef SC_ZSTD_CODEC
#include <zstd.h>
#endif
#ifdef SC_LZ4_CODEC
#include <lz4.h>
#endif

namespace sc::io {

  namespace {

    [[noreturn]] void throwTooSmall() { throw std::length_error("sc::io: the output of a codec is too small"); }

    class NoneCodec final : public Codec {
    public:
      [[nodiscard]] uint32_t id() const noexcept override { return NONE_CODEC_ID; }

      [[nodiscard]] size_t maxPacked(size_t raw) const noexcept override { return raw; }

      [[nodiscard]] size_t pack(std::span<const std::byte> raw, std::span<std::byte> out) const override {
        if (out.size() < raw.size()) {
          throwTooSmall();
        }
        std::ranges::copy(raw, out.begin());
        return raw.size();
      }

      [[nodiscard]] bool unpack(std::span<const std::byte> packed, std::span<std::byte> out) const override {
        if (packed.size() != out.size()) {
          return false;
        }
        std::ranges::copy(packed, out.begin());
        return true;
      }
    };

    constexpr NoneCodec NONE;

#ifdef SC_ZSTD_CODEC
    class ZstdCodec final : public Codec {
    public:
      [[nodiscard]] uint32_t id() const noexcept override { return ZSTD_CODEC_ID; }

      [[nodiscard]] size_t maxPacked(size_t raw) const override {
        const size_t bound = ZSTD_compressBound(raw);
        if (ZSTD_isError(bound) != 0) {
          throw std::length_error("sc::io: a block too large for zstd");
        }
        return bound;
      }

      [[nodiscard]] size_t pack(std::span<const std::byte> raw, std::span<std::byte> out) const override {
        if (out.size() < maxPacked(raw.size())) {
          throwTooSmall();
        }
        const size_t packed = ZSTD_compress(out.data(), out.size(), raw.data(), raw.size(), LEVEL);
        // With the room of ZSTD_compressBound only a lack of memory is left.
        if (ZSTD_isError(packed) != 0) {
          throw std::runtime_error(ZSTD_getErrorName(packed));
        }
        return packed;
      }

      [[nodiscard]] bool unpack(std::span<const std::byte> packed, std::span<std::byte> out) const override {
        const size_t unpacked = ZSTD_decompress(out.data(), out.size(), packed.data(), packed.size());
        return ZSTD_isError(unpacked) == 0 && unpacked == out.size();
      }

    private:
      static constexpr int LEVEL = 1;
    };

    constexpr ZstdCodec ZSTD;
#endif

#ifdef SC_LZ4_CODEC
    class Lz4Codec final : public Codec {
    public:
      [[nodiscard]] uint32_t id() const noexcept override { return LZ4_CODEC_ID; }

      [[nodiscard]] size_t maxPacked(size_t raw) const override {
        if (raw > size_t{LZ4_MAX_INPUT_SIZE}) {
          throw std::length_error("sc::io: a block too large for LZ4");
        }
        return static_cast<size_t>(LZ4_compressBound(static_cast<int>(raw)));
      }

      [[nodiscard]] size_t pack(std::span<const std::byte> raw, std::span<std::byte> out) const override {
        if (out.size() < maxPacked(raw.size())) {
          throwTooSmall();
        }
        // Takes no more than an int, and a bound fits into one as well.
        const int capacity = static_cast<int>(std::min(out.size(), size_t{std::numeric_limits<int>::max()}));
        const int packed =
            LZ4_compress_default(reinterpret_cast<const char *>(raw.data()), reinterpret_cast<char *>(out.data()),
                                 static_cast<int>(raw.size()), capacity);
        // Not with the room of LZ4_compressBound.
        if (packed <= 0) {
          throw std::runtime_error("sc::io: LZ4 could not pack a block");
        }
        return static_cast<size_t>(packed);
      }

      [[nodiscard]] bool unpack(std::span<const std::byte> packed, std::span<std::byte> out) const override {
        constexpr auto LIMIT = size_t{std::numeric_limits<int>::max()};
        if (packed.size() > LIMIT || out.size() > LIMIT) {
          return false;
        }
        const int unpacked =
            LZ4_decompress_safe(reinterpret_cast<const char *>(packed.data()), reinterpret_cast<char *>(out.data()),
                                static_cast<int>(packed.size()), static_cast<int>(out.size()));
        return unpacked >= 0 && static_cast<size_t>(unpacked) == out.size();
      }
    };

    constexpr Lz4Codec LZ4;
#endif

    constexpr std::array BUILT_IN{
        static_cast<const Codec *>(&NONE),
#ifdef SC_ZSTD_CODEC
        static_cast<const Codec *>(&ZSTD),
#endif
#ifdef SC_LZ4_CODEC
        static_cast<const Codec *>(&LZ4),
#endif
    };

  } // namespace

  const Codec &noneCodec() noexcept { return NONE; }

  const Codec *zstdCodec() noexcept {
#ifdef SC_ZSTD_CODEC
    return &ZSTD;
#else
    return nullptr;
#endif
  }

  const Codec *lz4Codec() noexcept {
#ifdef SC_LZ4_CODEC
    return &LZ4;
#else
    return nullptr;
#endif
  }

  const Codec &defaultCodec() noexcept {
    if (const Codec *const zstd = zstdCodec()) {
      return *zstd;
    }
    if (const Codec *const lz4 = lz4Codec()) {
      return *lz4;
    }
    return NONE;
  }

  std::span<const Codec *const> builtInCodecs() noexcept { return BUILT_IN; }

} // namespace sc::io
