#pragma once

#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__APPLE__) || defined(_POSIX_VERSION)
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstring>
#endif

namespace atomwal {

// Durable byte-addressed log media. The recovery kernel only depends on this
// interface, which makes the same codec/recovery code usable with:
//   * MemoryStorage      - in-process media for tests and embedded RAM logs;
//   * PosixFileStorage   - real append-only WAL file (pread/pwrite + fsync);
//   * fault decorators   - crash/bit-flip injection (see fault_injection.hpp).
class ILogStorage {
public:
  virtual ~ILogStorage() = default;

  [[nodiscard]] virtual std::uint64_t size() const = 0;

  // Read exactly n bytes at offset. Returns ShortRead if the range extends
  // past end of media; IoError for underlying failures.
  [[nodiscard]] virtual Status read_at(std::uint64_t offset, std::uint8_t* dst,
                                       std::size_t n) const = 0;

  // Append n bytes at the current end of media. Implementations must write
  // the whole range or return an error (a partial prefix left on media is a
  // valid crash tear that recovery must truncate).
  virtual Status append(const std::uint8_t* data, std::size_t n) = 0;

  // Set the media size to new_size. Recovery uses this to precisely remove a
  // corrupt/torn tail back to the last intact batch boundary.
  virtual Status truncate(std::uint64_t new_size) = 0;

  // Persist cached writes to stable media (fsync / flush).
  virtual Status sync() = 0;
};

// Resizable RAM-backed media. Useful for unit tests, crash sweeps and
// embedded deployments that keep the WAL in a memory-mapped region.
class MemoryStorage final : public ILogStorage {
public:
  MemoryStorage() = default;
  explicit MemoryStorage(std::vector<std::uint8_t> image) : image_(std::move(image)) {}

  [[nodiscard]] std::uint64_t size() const override {
    return static_cast<std::uint64_t>(image_.size());
  }

  [[nodiscard]] Status read_at(std::uint64_t offset, std::uint8_t* dst,
                               std::size_t n) const override {
    if (n == 0) {
      return Status::success();
    }
    if (offset > image_.size() || n > image_.size() - offset) {
      return Status::failure(WalError::ShortRead, "memory media range out of bounds");
    }
    std::memcpy(dst, image_.data() + static_cast<std::size_t>(offset), n);
    return Status::success();
  }

  Status append(const std::uint8_t* data, std::size_t n) override {
    image_.insert(image_.end(), data, data + n);
    return Status::success();
  }

  Status truncate(std::uint64_t new_size) override {
    if (new_size > image_.size()) {
      return Status::failure(WalError::InvalidArgument,
                            "MemoryStorage::truncate cannot extend media");
    }
    image_.resize(static_cast<std::size_t>(new_size));
    return Status::success();
  }

  Status sync() override { return Status::success(); }

  [[nodiscard]] const std::vector<std::uint8_t>& image() const noexcept { return image_; }
  [[nodiscard]] std::vector<std::uint8_t> release_image() { return std::move(image_); }
  void load_image(std::vector<std::uint8_t> image) { image_ = std::move(image); }
  void clear() { image_.clear(); }

private:
  std::vector<std::uint8_t> image_;
};

#if defined(__linux__) || defined(__APPLE__) || defined(_POSIX_VERSION)

// POSIX file-backed WAL. All IO is positional (pread/pwrite) against a fd
// opened O_RDWR|O_CREAT|O_CLOEXEC; the cached end offset tracks append
// position so recovery truncate() is immediately consistent.
class PosixFileStorage final : public ILogStorage {
public:
  PosixFileStorage() = default;

  ~PosixFileStorage() override { close(); }

  PosixFileStorage(const PosixFileStorage&) = delete;
  PosixFileStorage& operator=(const PosixFileStorage&) = delete;

  PosixFileStorage(PosixFileStorage&& other) noexcept
      : fd_(other.fd_), size_(other.size_), path_(std::move(other.path_)) {
    other.fd_ = -1;
    other.size_ = 0;
  }

  PosixFileStorage& operator=(PosixFileStorage&& other) noexcept {
    if (this != &other) {
      close();
      fd_ = other.fd_;
      size_ = other.size_;
      path_ = std::move(other.path_);
      other.fd_ = -1;
      other.size_ = 0;
    }
    return *this;
  }

  // Opens (and optionally creates) the WAL file. Existing files keep their
  // contents; size is learned via fstat so recovery can scan the whole log.
  static Status open(const std::string& path, PosixFileStorage& out, bool create = true) {
    out.close();
    int flags = O_RDWR | O_CLOEXEC;
    if (create) {
      flags |= O_CREAT;
    }
    int fd = ::open(path.c_str(), flags, static_cast<mode_t>(0644));
    if (fd < 0) {
      return Status::failure(WalError::IoError,
                             std::string("open failed: ") + std::strerror(errno));
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
      const int saved = errno;
      ::close(fd);
      return Status::failure(WalError::IoError,
                             std::string("fstat failed: ") + std::strerror(saved));
    }
    out.fd_ = fd;
    out.size_ = static_cast<std::uint64_t>(st.st_size);
    out.path_ = path;
    return Status::success();
  }

  void close() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
    size_ = 0;
    path_.clear();
  }

  [[nodiscard]] int fd() const noexcept { return fd_; }
  [[nodiscard]] const std::string& path() const noexcept { return path_; }

  [[nodiscard]] std::uint64_t size() const override { return size_; }

  [[nodiscard]] Status read_at(std::uint64_t offset, std::uint8_t* dst,
                              std::size_t n) const override {
    if (fd_ < 0) {
      return Status::failure(WalError::IoError, "storage closed");
    }
    std::size_t done = 0;
    while (done < n) {
      ssize_t result = ::pread(fd_, dst + done, n - done,
                                static_cast<off_t>(offset + done));
      if (result == 0) {
        return Status::failure(WalError::ShortRead, "unexpected EOF");
      }
      if (result < 0) {
        if (errno == EINTR) {
          continue;
        }
        return Status::failure(WalError::IoError,
                               std::string("pread failed: ") + std::strerror(errno));
      }
      done += static_cast<std::size_t>(result);
    }
    return Status::success();
  }

  Status append(const std::uint8_t* data, std::size_t n) override {
    if (fd_ < 0) {
      return Status::failure(WalError::IoError, "storage closed");
    }
    std::size_t done = 0;
    while (done < n) {
      ssize_t result = ::pwrite(fd_, data + done, n - done,
                                 static_cast<off_t>(size_ + done));
      if (result < 0) {
        if (errno == EINTR) {
          continue;
        }
        size_ += done;
        return Status::failure(WalError::IoError,
                               std::string("pwrite failed: ") + std::strerror(errno));
      }
      done += static_cast<std::size_t>(result);
    }
    size_ += n;
    return Status::success();
  }

  Status truncate(std::uint64_t new_size) override {
    if (fd_ < 0) {
      return Status::failure(WalError::IoError, "storage closed");
    }
    while (::ftruncate(fd_, static_cast<off_t>(new_size)) != 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::failure(WalError::IoError,
                             std::string("ftruncate failed: ") + std::strerror(errno));
    }
    size_ = new_size;
    return Status::success();
  }

  Status sync() override {
    if (fd_ < 0) {
      return Status::failure(WalError::IoError, "storage closed");
    }
    while (::fsync(fd_) != 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::failure(WalError::IoError,
                             std::string("fsync failed: ") + std::strerror(errno));
    }
    return Status::success();
  }

  // Best-effort directory fsync after creating a new WAL file so the directory
  // entry itself survives power loss.
  static Status fsync_parent_directory(const std::string& path) {
    std::filesystem::path parent = std::filesystem::path(path).parent_path();
    std::string dir = parent.empty() ? std::string(".") : parent.string();
    int dir_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
      return Status::failure(WalError::IoError,
                             std::string("open directory failed: ") + std::strerror(errno));
    }
    Status result = Status::success();
    if (::fsync(dir_fd) != 0) {
      result = Status::failure(WalError::IoError,
                               std::string("fsync directory failed: ") + std::strerror(errno));
    }
    ::close(dir_fd);
    return result;
  }

private:
  int fd_ = -1;
  std::uint64_t size_ = 0;
  std::string path_;
};

#endif  // POSIX

}  // namespace atomwal
