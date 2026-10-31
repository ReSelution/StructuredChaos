#include "sc/io/atomic_file.hpp"

#include <algorithm>
#include <cerrno>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sc::io {

  namespace {

#ifdef _WIN32
    [[nodiscard]] std::error_code lastError() noexcept {
      return {static_cast<int>(GetLastError()), std::system_category()};
    }
    [[nodiscard]] HANDLE handleOf(intptr_t value) noexcept { return reinterpret_cast<HANDLE>(value); }
#else
    [[nodiscard]] std::error_code lastError() noexcept { return {errno, std::system_category()}; }

    // The new name of a file is on the disk only with its directory.
    [[nodiscard]] std::error_code syncDirectory(const std::filesystem::path &file) noexcept {
      const std::filesystem::path parent = file.has_parent_path() ? file.parent_path() : std::filesystem::path{"."};
      const int directory = ::open(parent.c_str(), O_RDONLY | O_CLOEXEC);
      if (directory < 0) {
        return lastError();
      }
      std::error_code error;
      if (::fsync(directory) != 0) {
        error = lastError();
      }
      ::close(directory);
      return error;
    }
#endif

  } // namespace

  std::expected<AtomicFile, std::error_code> AtomicFile::create(std::filesystem::path path, size_t most) {
    AtomicFile file;
    file.m_temporary = path;
    file.m_temporary += ".tmp";
    file.m_path = std::move(path);
    // A mapping of nothing is an error, a file of nothing is not.
    file.m_most = std::max<size_t>(most, 1);
#ifdef _WIN32
    const HANDLE handle = CreateFileW(file.m_temporary.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      return std::unexpected(lastError());
    }
    file.m_file = reinterpret_cast<intptr_t>(handle);
    // A file that is not sparse gets its clusters with its size, or the error.
    LARGE_INTEGER size{};
    size.QuadPart = static_cast<LONGLONG>(file.m_most);
    if (SetFilePointerEx(handle, size, nullptr, FILE_BEGIN) == 0 || SetEndOfFile(handle) == 0) {
      return std::unexpected(lastError());
    }
    const HANDLE mapping =
        CreateFileMappingW(handle, nullptr, PAGE_READWRITE, static_cast<DWORD>(size.HighPart), size.LowPart, nullptr);
    if (mapping == nullptr) {
      return std::unexpected(lastError());
    }
    file.m_mapping = reinterpret_cast<intptr_t>(mapping);
    void *const view = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0);
    if (view == nullptr) {
      return std::unexpected(lastError());
    }
    file.m_bytes = static_cast<std::byte *>(view);
#else
    const int descriptor = ::open(file.m_temporary.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (descriptor < 0) {
      return std::unexpected(lastError());
    }
    file.m_file = descriptor;
#ifdef __linux__
    // Returns the error, errno stays as it is.
    if (const int error = ::posix_fallocate(descriptor, 0, static_cast<off_t>(file.m_most)); error != 0) {
      return std::unexpected(std::error_code{error, std::system_category()});
    }
#else
    if (::ftruncate(descriptor, static_cast<off_t>(file.m_most)) != 0) {
      return std::unexpected(lastError());
    }
#endif
    void *const view = ::mmap(nullptr, file.m_most, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
    if (view == MAP_FAILED) {
      return std::unexpected(lastError());
    }
    file.m_bytes = static_cast<std::byte *>(view);
#endif
    return file;
  }

  AtomicFile::~AtomicFile() {
    if (m_temporary.empty()) {
      return;
    }
    unmap();
    closeFile();
    std::error_code ignored;
    std::filesystem::remove(m_temporary, ignored);
  }

  void AtomicFile::unmap() noexcept {
#ifdef _WIN32
    if (m_bytes != nullptr) {
      UnmapViewOfFile(m_bytes);
    }
    if (m_mapping != -1) {
      CloseHandle(handleOf(m_mapping));
    }
    m_mapping = -1;
#else
    if (m_bytes != nullptr) {
      ::munmap(m_bytes, m_most);
    }
#endif
    m_bytes = nullptr;
  }

  void AtomicFile::closeFile() noexcept {
    if (m_file == -1) {
      return;
    }
#ifdef _WIN32
    CloseHandle(handleOf(m_file));
#else
    ::close(static_cast<int>(m_file));
#endif
    m_file = -1;
  }

  std::expected<void, std::error_code> AtomicFile::commit(size_t size) {
#ifdef _WIN32
    const HANDLE handle = handleOf(m_file);
    if (FlushViewOfFile(m_bytes, 0) == 0) {
      return std::unexpected(lastError());
    }
    unmap();
    LARGE_INTEGER end{};
    end.QuadPart = static_cast<LONGLONG>(size);
    if (SetFilePointerEx(handle, end, nullptr, FILE_BEGIN) == 0 || SetEndOfFile(handle) == 0 ||
        FlushFileBuffers(handle) == 0) {
      return std::unexpected(lastError());
    }
    closeFile();
    if (MoveFileExW(m_temporary.c_str(), m_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
      return std::unexpected(lastError());
    }
#else
    unmap();
    const int descriptor = static_cast<int>(m_file);
    if (::ftruncate(descriptor, static_cast<off_t>(size)) != 0 || ::fsync(descriptor) != 0) {
      return std::unexpected(lastError());
    }
    closeFile();
    if (::rename(m_temporary.c_str(), m_path.c_str()) != 0) {
      return std::unexpected(lastError());
    }
    // From here on the new file is there, whatever this says.
    m_temporary.clear();
    if (const std::error_code error = syncDirectory(m_path)) {
      return std::unexpected(error);
    }
#endif
#ifdef _WIN32
    m_temporary.clear();
#endif
    return {};
  }

} // namespace sc::io
