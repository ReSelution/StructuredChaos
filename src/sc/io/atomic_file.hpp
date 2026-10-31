#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <system_error>
#include <utility>

namespace sc::io {

  // A file that is written through memory and appears at its path in one step:
  // whoever looks finds the old file or the whole new one, also after a crash
  // or a loss of power. For a saved game, where a half written file would take
  // the last good one with it.
  //
  //   auto file = AtomicFile::create("slot1.sav", most);
  //   size_t size = fill(file->bytes());
  //   auto done = file->commit(size);
  //
  // The room is reserved on the disk first, so a disk without room is an error
  // of create: writing to memory of a file without its room would end the
  // program with SIGBUS (on Windows EXCEPTION_IN_PAGE_ERROR) instead. It asks
  // for all of most, even if less is used in the end.
  //
  // Next to the file lies path + ".tmp" until commit or the end of the object;
  // one left by a crash is overwritten by the next create. So one writer per
  // path at a time.
  class AtomicFile {
  public:
    [[nodiscard]] static std::expected<AtomicFile, std::error_code> create(std::filesystem::path path, size_t most);

    AtomicFile(AtomicFile &&other) noexcept { swap(other); }
    AtomicFile &operator=(AtomicFile &&other) noexcept {
      swap(other);
      return *this;
    }
    AtomicFile(const AtomicFile &) = delete;
    AtomicFile &operator=(const AtomicFile &) = delete;

    // Unless it was committed, the new file goes, and the old one stays.
    ~AtomicFile();

    // What create asked for. May be written from several threads.
    [[nodiscard]] std::span<std::byte> bytes() const noexcept { return {m_bytes, m_most}; }

    // Makes the first size bytes the file at the path, once they are on the
    // disk. On an error the old file stays. Only once.
    [[nodiscard]] std::expected<void, std::error_code> commit(size_t size);

  private:
    AtomicFile() = default;

    void swap(AtomicFile &other) noexcept {
      std::swap(m_path, other.m_path);
      std::swap(m_temporary, other.m_temporary);
      std::swap(m_bytes, other.m_bytes);
      std::swap(m_most, other.m_most);
      std::swap(m_file, other.m_file);
      std::swap(m_mapping, other.m_mapping);
    }

    void unmap() noexcept;
    void closeFile() noexcept;

    std::filesystem::path m_path;
    std::filesystem::path m_temporary;
    std::byte *m_bytes = nullptr;
    size_t m_most = 0;
    // A descriptor, or a HANDLE on Windows; -1 for none. The mapping is Windows only.
    intptr_t m_file = -1;
    intptr_t m_mapping = -1;
  };

} // namespace sc::io
