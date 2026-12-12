#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace metric_downsample::file_util {

class Fd {
 public:
  Fd() = default;
  explicit Fd(int fd) : fd_(fd) {}
  ~Fd() { reset(); }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  Fd(Fd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  Fd& operator=(Fd&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  int get() const noexcept { return fd_; }
  bool valid() const noexcept { return fd_ >= 0; }
  int release() noexcept { int result = fd_; fd_ = -1; return result; }

  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

inline std::string errno_message(const char* operation) {
  return std::string(operation) + ": " + std::strerror(errno) + " (errno=" +
         std::to_string(errno) + ")";
}

inline int open_file(const std::filesystem::path& path, int flags,
                     mode_t mode = 0644) {
  int fd = ::open(path.c_str(), flags, mode);
  if (fd < 0) {
    throw std::runtime_error(errno_message(("open " + path.string()).c_str()));
  }
  return fd;
}

inline void write_all(int fd, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const unsigned char*>(data);
  std::size_t offset = 0;
  while (offset < size) {
    ssize_t written = ::write(fd, bytes + offset, size - offset);
    if (written < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error(errno_message("write"));
    }
    if (written == 0) {
      throw std::runtime_error("write returned zero bytes");
    }
    offset += static_cast<std::size_t>(written);
  }
}

inline void pwrite_all(int fd, const void* data, std::size_t size,
                       std::uint64_t offset) {
  const auto* bytes = static_cast<const unsigned char*>(data);
  std::size_t done = 0;
  while (done < size) {
    ssize_t written = ::pwrite(fd, bytes + done, size - done,
                               static_cast<off_t>(offset + done));
    if (written < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error(errno_message("pwrite"));
    }
    if (written == 0) {
      throw std::runtime_error("pwrite returned zero bytes");
    }
    done += static_cast<std::size_t>(written);
  }
}

inline void pread_all(int fd, void* data, std::size_t size,
                      std::uint64_t offset) {
  auto* bytes = static_cast<unsigned char*>(data);
  std::size_t done = 0;
  while (done < size) {
    ssize_t read_count = ::pread(fd, bytes + done, size - done,
                                 static_cast<off_t>(offset + done));
    if (read_count < 0) {
      if (errno == EINTR) continue;
      throw std::runtime_error(errno_message("pread"));
    }
    if (read_count == 0) {
      throw std::runtime_error("short read");
    }
    done += static_cast<std::size_t>(read_count);
  }
}

inline bool pread_exact(int fd, void* data, std::size_t size,
                        std::uint64_t offset) {
  auto* bytes = static_cast<unsigned char*>(data);
  std::size_t done = 0;
  while (done < size) {
    ssize_t read_count = ::pread(fd, bytes + done, size - done,
                                 static_cast<off_t>(offset + done));
    if (read_count < 0) {
      if (errno == EINTR) continue;
      if (errno == EIO) return false;
      throw std::runtime_error(errno_message("pread"));
    }
    if (read_count == 0) return false;
    done += static_cast<std::size_t>(read_count);
  }
  return true;
}

inline std::uint64_t file_size(int fd) {
  struct stat status {};
  if (::fstat(fd, &status) != 0) {
    throw std::runtime_error(errno_message("fstat"));
  }
  return static_cast<std::uint64_t>(status.st_size);
}

inline void fsync_fd(int fd) {
  if (::fsync(fd) != 0 && errno != EINVAL) {
    throw std::runtime_error(errno_message("fsync"));
  }
}

inline void fsync_directory(const std::filesystem::path& directory) {
  Fd fd(open_file(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  fsync_fd(fd.get());
}

inline void truncate_file(int fd, std::uint64_t size) {
  if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
    throw std::runtime_error(errno_message("ftruncate"));
  }
}

inline void remove_if_exists(const std::filesystem::path& path) {
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    throw std::runtime_error(errno_message(("unlink " + path.string()).c_str()));
  }
}

}  // namespace metric_downsample::file_util
