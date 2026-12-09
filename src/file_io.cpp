#include "ps/file_io.hpp"

#include "ps/types.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ps {

namespace {

[[noreturn]] void throw_io_error(const std::string& operation, const std::filesystem::path& path) {
    const int error = errno;
    throw PsError(operation + " failed for " + path.string() + ": " + std::strerror(error));
}

} // namespace

File::~File() {
    close();
}

File::File(File&& other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
}

File& File::operator=(File&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

File File::open_read(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        throw_io_error("open read", path);
    }
    return File(fd);
}

File File::open_read_write(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        throw_io_error("open read/write", path);
    }
    return File(fd);
}

File File::open_write_create(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw_io_error("create write", path);
    }
    return File(fd);
}

File File::open_append_create(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw_io_error("open append", path);
    }
    return File(fd);
}

std::size_t File::write_some(std::span<const std::uint8_t> bytes) {
    ssize_t written;
    do {
        written = ::write(fd_, bytes.data(), bytes.size());
    } while (written < 0 && errno == EINTR);
    if (written < 0) {
        throw PsError("write failed: " + std::string(std::strerror(errno)));
    }
    return static_cast<std::size_t>(written);
}

void File::write_all(std::span<const std::uint8_t> bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const std::size_t written = write_some(bytes.subspan(offset));
        if (written == 0) {
            throw PsError("write made no progress");
        }
        offset += written;
    }
}

std::size_t File::read_some(std::span<std::uint8_t> bytes) {
    ssize_t read_count;
    do {
        read_count = ::read(fd_, bytes.data(), bytes.size());
    } while (read_count < 0 && errno == EINTR);
    if (read_count < 0) {
        throw PsError("read failed: " + std::string(std::strerror(errno)));
    }
    return static_cast<std::size_t>(read_count);
}

void File::read_exact(std::span<std::uint8_t> bytes) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const std::size_t read_count = read_some(bytes.subspan(offset));
        if (read_count == 0) {
            throw CorruptionError("unexpected end of file while reading");
        }
        offset += read_count;
    }
}

std::size_t File::pread_some(std::span<std::uint8_t> bytes, std::uint64_t offset) const {
    ssize_t read_count;
    do {
        read_count = ::pread(fd_, bytes.data(), bytes.size(), static_cast<off_t>(offset));
    } while (read_count < 0 && errno == EINTR);
    if (read_count < 0) {
        throw PsError("pread failed: " + std::string(std::strerror(errno)));
    }
    return static_cast<std::size_t>(read_count);
}

void File::pread_exact(std::span<std::uint8_t> bytes, std::uint64_t offset) const {
    std::size_t consumed = 0;
    while (consumed < bytes.size()) {
        const std::size_t read_count = pread_some(bytes.subspan(consumed), offset + consumed);
        if (read_count == 0) {
            throw CorruptionError("unexpected end of file while preading");
        }
        consumed += read_count;
    }
}

std::uint64_t File::size() const {
    struct stat status {};
    if (::fstat(fd_, &status) != 0) {
        throw PsError("fstat failed: " + std::string(std::strerror(errno)));
    }
    return static_cast<std::uint64_t>(status.st_size);
}

void File::truncate(std::uint64_t size) const {
    if (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
        throw PsError("ftruncate failed: " + std::string(std::strerror(errno)));
    }
}

void File::fsync() const {
    if (::fsync(fd_) != 0) {
        throw PsError("fsync failed: " + std::string(std::strerror(errno)));
    }
}

void File::close() {
    if (fd_ >= 0) {
        const int fd = fd_;
        fd_ = -1;
        while (::close(fd) != 0 && errno == EINTR) {
        }
    }
}

void ensure_directory(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::create_directories(path, error);
    if (error) {
        throw PsError("cannot create directory " + path.string() + ": " + error.message());
    }
}

void fsync_directory(const std::filesystem::path& path) {
    File directory = File::open_read(path);
    directory.fsync();
}

void rename_atomic(const std::filesystem::path& source, const std::filesystem::path& target) {
    if (::rename(source.c_str(), target.c_str()) != 0) {
        throw_io_error("rename", source);
    }
}

void remove_path_if_exists(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::remove(path, error);
    if (error) {
        throw PsError("cannot remove " + path.string() + ": " + error.message());
    }
}

std::string temporary_directory() {
    if (const char* environment = std::getenv("TMPDIR"); environment != nullptr && *environment != '\0') {
        return environment;
    }
    std::error_code error;
    const auto path = std::filesystem::temp_directory_path(error);
    if (!error) {
        return path.string();
    }
    return "/tmp";
}

} // namespace ps
