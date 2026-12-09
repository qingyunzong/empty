#include "ringlog/posix_storage.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace ringlog {
namespace {

[[noreturn]] void throw_system_error(const char* operation, const std::filesystem::path& path) {
    const int error = errno;
    throw std::runtime_error(std::string(operation) + " failed for " + path.string() + ": " +
                             std::strerror(error) + " (" + std::to_string(error) + ")");
}

void read_exact(int fd, std::uint64_t offset, void* destination, std::uint64_t length) {
    auto* bytes = static_cast<std::uint8_t*>(destination);
    std::uint64_t done = 0;
    while (done < length) {
        const ssize_t result = ::pread(fd, bytes + done, length - done,
                                        static_cast<off_t>(offset + done));
        if (result == 0) {
            throw std::runtime_error("short read: unexpected end of segment file");
        }
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(std::string("pread failed: ") + std::strerror(errno));
        }
        done += static_cast<std::uint64_t>(result);
    }
}

void write_exact(int fd, std::uint64_t offset, const void* source, std::uint64_t length) {
    const auto* bytes = static_cast<const std::uint8_t*>(source);
    std::uint64_t done = 0;
    while (done < length) {
        const ssize_t result = ::pwrite(fd, bytes + done, length - done,
                                         static_cast<off_t>(offset + done));
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(std::string("pwrite failed: ") + std::strerror(errno));
        }
        if (result == 0) {
            throw std::runtime_error("pwrite returned zero");
        }
        done += static_cast<std::uint64_t>(result);
    }
}

} // namespace

PosixStorage::PosixStorage(const std::filesystem::path& path, std::uint64_t capacity,
                           bool create)
    : fd_(-1), size_(capacity) {
    int flags = O_RDWR | O_CLOEXEC;
    if (create) {
        flags |= O_CREAT;
    }
    fd_ = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR | S_IRGRP);
    if (fd_ < 0) {
        throw_system_error("open", path);
    }

    struct stat status{};
    if (::fstat(fd_, &status) != 0) {
        throw_system_error("fstat", path);
    }
    size_ = static_cast<std::uint64_t>(status.st_size);

    if (create && size_ < capacity) {
        if (::ftruncate(fd_, static_cast<off_t>(capacity)) != 0) {
            throw_system_error("ftruncate", path);
        }
#if defined(__linux__)
        if (::fallocate(fd_, 0, 0, static_cast<off_t>(capacity)) != 0) {
            if (errno != EOPNOTSUPP && errno != ENOSYS) {
                throw_system_error("fallocate", path);
            }
        }
#endif
        size_ = capacity;
    }
}

PosixStorage::~PosixStorage() {
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

std::uint64_t PosixStorage::size() const {
    return size_;
}

void PosixStorage::read_at(std::uint64_t offset, void* destination,
                           std::uint64_t length) const {
    if (offset + length > size_) {
        throw std::out_of_range("storage read exceeds segment size");
    }
    read_exact(fd_, offset, destination, length);
}

void PosixStorage::write_at(std::uint64_t offset, const void* source, std::uint64_t length) {
    if (offset + length > size_) {
        throw std::out_of_range("storage write exceeds segment size");
    }
    write_exact(fd_, offset, source, length);
}

void PosixStorage::sync() {
    if (::fdatasync(fd_) != 0) {
        throw std::runtime_error(std::string("fdatasync failed: ") + std::strerror(errno));
    }
}

StorageFactory make_posix_storage_factory(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    return [directory](std::uint32_t segment_id, std::uint64_t capacity) {
        char name[64];
        std::snprintf(name, sizeof(name), "segment-%04u.ring", segment_id);
        const std::filesystem::path path = directory / name;
        return std::make_unique<PosixStorage>(path, capacity, true);
    };
}

} // namespace ringlog
