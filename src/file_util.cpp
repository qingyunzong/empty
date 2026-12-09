#include "lve/file_util.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>

#include "lve/types.hpp"

namespace lve::file_util {

void ensure_directory(const std::filesystem::path& directory) {
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error) {
    throw LveError("failed to create directory " + directory.string() + ": " + error.message());
  }
}

void write_all(int file_descriptor, const void* data, std::size_t size) {
  const auto* bytes = static_cast<const unsigned char*>(data);
  std::size_t remaining = size;
  while (remaining > 0) {
    const ssize_t written = ::write(file_descriptor, bytes, remaining);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw LveError(std::string("write failed: ") + std::strerror(errno));
    }
    if (written == 0) {
      throw LveError("write returned zero bytes");
    }
    bytes += written;
    remaining -= static_cast<std::size_t>(written);
  }
}

void write_all(int file_descriptor, std::span<const std::byte> data) {
  write_all(file_descriptor, data.data(), data.size());
}

void fsync_fd(int file_descriptor) {
  if (::fsync(file_descriptor) != 0) {
    throw LveError(std::string("fsync failed: ") + std::strerror(errno));
  }
}

void fsync_directory(const std::filesystem::path& directory) {
  const int descriptor = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (descriptor < 0) {
    throw LveError("open directory for fsync failed: " + directory.string() + ": " +
                   std::strerror(errno));
  }
  try {
    fsync_fd(descriptor);
  } catch (...) {
    ::close(descriptor);
    throw;
  }
  if (::close(descriptor) != 0) {
    throw LveError(std::string("close directory failed: ") + std::strerror(errno));
  }
}

std::vector<std::byte> read_all(const std::filesystem::path& path) {
  const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    throw LveError("open file failed: " + path.string() + ": " + std::strerror(errno));
  }
  try {
    struct stat status {};
    if (::fstat(descriptor, &status) != 0) {
      throw LveError(std::string("fstat failed: ") + std::strerror(errno));
    }
    std::vector<std::byte> result(static_cast<std::size_t>(status.st_size));
    std::size_t offset = 0;
    while (offset < result.size()) {
      const ssize_t read_count = ::pread(descriptor, result.data() + offset,
                                        result.size() - offset, static_cast<off_t>(offset));
      if (read_count < 0) {
        if (errno == EINTR) {
          continue;
        }
        throw LveError(std::string("pread failed: ") + std::strerror(errno));
      }
      if (read_count == 0) {
        break;
      }
      offset += static_cast<std::size_t>(read_count);
    }
    result.resize(offset);
    return result;
  } catch (...) {
    ::close(descriptor);
    throw;
  }
}

void write_atomic(const std::filesystem::path& target, std::span<const std::byte> data) {
  const std::filesystem::path temporary = target.string() + ".tmp";
  const int descriptor = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (descriptor < 0) {
    throw LveError("open temporary file failed: " + temporary.string() + ": " +
                   std::strerror(errno));
  }
  try {
    write_all(descriptor, data);
    fsync_fd(descriptor);
    if (::close(descriptor) != 0) {
      throw LveError(std::string("close temporary file failed: ") + std::strerror(errno));
    }
  } catch (...) {
    ::close(descriptor);
    throw;
  }
  std::error_code rename_error;
  std::filesystem::rename(temporary, target, rename_error);
  if (rename_error) {
    throw LveError("rename bitmap failed: " + rename_error.message());
  }
  fsync_directory(target.parent_path().empty() ? std::filesystem::path(".") : target.parent_path());
}

}  // namespace lve::file_util
