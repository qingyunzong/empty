#include "wal.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace gpi::detail {

namespace {

std::string errnoMessage(const std::string& prefix) {
    return prefix + ": " + std::strerror(errno) + " (errno=" + std::to_string(errno) + ")";
}

void encodeU16LittleEndian(char* destination, std::uint16_t value) {
    destination[0] = static_cast<char>(value & 0xffU);
    destination[1] = static_cast<char>((value >> 8) & 0xffU);
}

std::uint16_t readU16LittleEndian(const char* source) {
    return static_cast<std::uint16_t>(
        static_cast<unsigned char>(source[0]) |
        (static_cast<std::uint16_t>(static_cast<unsigned char>(source[1])) << 8));
}

void encodeU32LittleEndian(char* destination, std::uint32_t value) {
    destination[0] = static_cast<char>(value & 0xffU);
    destination[1] = static_cast<char>((value >> 8) & 0xffU);
    destination[2] = static_cast<char>((value >> 16) & 0xffU);
    destination[3] = static_cast<char>((value >> 24) & 0xffU);
}

void encodeU64LittleEndian(char* destination, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        destination[i] = static_cast<char>((value >> (8 * i)) & 0xffULL);
    }
}

}  // namespace

void createDirectoryIfNeeded(const std::string& directory, bool create) {
    struct stat status{};
    if (::stat(directory.c_str(), &status) == 0) {
        if (!S_ISDIR(status.st_mode)) {
            throw StorageError("data path is not a directory: " + directory);
        }
        return;
    }
    if (errno != ENOENT) {
        throw StorageError(errnoMessage("cannot stat data directory"));
    }
    if (!create) {
        throw StorageError("data directory does not exist: " + directory);
    }
    if (::mkdir(directory.c_str(), 0755) != 0 && errno != EEXIST) {
        throw StorageError(errnoMessage("cannot create data directory"));
    }
}

int acquireDirectoryLock(const std::string& directory) {
    const std::string lock_path = directory + "/gpi.lock";
    int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        throw StorageError(errnoMessage("cannot open lock file"));
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int saved = errno;
        ::close(fd);
        if (saved == EWOULDBLOCK || saved == EAGAIN) {
            throw StorageError("database directory is already open by another process: " + directory);
        }
        throw StorageError(std::string("cannot lock database directory: ") + std::strerror(saved));
    }
    return fd;
}

void releaseDirectoryLock(int lock_fd) {
    if (lock_fd >= 0) {
        ::flock(lock_fd, LOCK_UN);
        ::close(lock_fd);
    }
}

void fsyncDirectory(const std::string& directory) {
    int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        throw StorageError(errnoMessage("cannot open directory for fsync"));
    }
    if (::fsync(fd) != 0 && errno != EINVAL) {
        const int saved = errno;
        ::close(fd);
        throw StorageError(std::string("cannot fsync directory: ") + std::strerror(saved));
    }
    if (::close(fd) != 0) {
        throw StorageError(errnoMessage("cannot close directory fsync fd"));
    }
}

std::unique_ptr<WalLog> WalLog::open(const std::string& path, bool fsync_on_commit) {
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        throw StorageError(errnoMessage("cannot open WAL"));
    }
    try {
        return std::unique_ptr<WalLog>(new WalLog(path, fd, fsync_on_commit));
    } catch (...) {
        ::close(fd);
        throw;
    }
}

WalLog::WalLog(std::string path, int fd, bool fsync_on_commit)
    : path_(std::move(path)), fd_(fd), fsync_on_commit_(fsync_on_commit) {}

WalLog::~WalLog() {
    close();
}

void WalLog::writeAll(const void* data, std::size_t size) {
    const auto* pointer = static_cast<const unsigned char*>(data);
    while (size > 0) {
        ssize_t written = ::write(fd_, pointer, size);
        if (written < 0) {
            if (errno == EINTR) continue;
            throw StorageError(errnoMessage("WAL write failed"));
        }
        if (written == 0) {
            throw StorageError("WAL write made no progress");
        }
        pointer += static_cast<std::size_t>(written);
        size -= static_cast<std::size_t>(written);
    }
}

bool WalLog::readExact(void* data, std::size_t size) {
    auto* pointer = static_cast<unsigned char*>(data);
    while (size > 0) {
        ssize_t read_count = ::read(fd_, pointer, size);
        if (read_count < 0) {
            if (errno == EINTR) continue;
            throw StorageError(errnoMessage("WAL read failed"));
        }
        if (read_count == 0) return false;
        pointer += static_cast<std::size_t>(read_count);
        size -= static_cast<std::size_t>(read_count);
    }
    return true;
}

std::uint64_t WalLog::appendBatch(std::string_view payload) {
    if (payload.size() > kMaxPayloadSize) {
        throw GpiError("WAL batch payload is too large");
    }

    const std::uint64_t sequence = next_sequence_++;
    frame_buffer_.clear();
    frame_buffer_.reserve(kHeaderSize + payload.size() + kCrcSize);

    char header[kHeaderSize]{};
    std::memcpy(header, kWalMagic, sizeof(kWalMagic));
    encodeU16LittleEndian(header + 4, kWalVersion);
    header[6] = static_cast<char>(kFrameBatch);
    header[7] = 0;
    encodeU32LittleEndian(header + 8, static_cast<std::uint32_t>(payload.size()));
    encodeU64LittleEndian(header + 12, sequence);

    std::uint32_t crc = crc32Update(0xffffffffU, header, kHeaderSize);
    crc = crc32Update(crc, payload.data(), payload.size());
    crc = crc32Finish(crc);

    frame_buffer_.append(header, kHeaderSize);
    frame_buffer_.append(payload.data(), payload.size());
    char crc_bytes[kCrcSize];
    encodeU32LittleEndian(crc_bytes, crc);
    frame_buffer_.append(crc_bytes, kCrcSize);

    writeAll(frame_buffer_.data(), frame_buffer_.size());
    if (fsync_on_commit_) {
        if (::fsync(fd_) != 0) {
            throw StorageError(errnoMessage("WAL fsync failed"));
        }
    }

    last_sequence_ = sequence;
    bytes_ += frame_buffer_.size();
    ++frame_count_;
    return sequence;
}

void WalLog::replay(const std::function<void(std::uint64_t, const std::string&)>& visitor) {
    if (::lseek(fd_, 0, SEEK_SET) == -1) {
        throw StorageError(errnoMessage("cannot rewind WAL"));
    }

    std::uint64_t valid_end = 0;
    std::uint64_t frames = 0;
    char header[kHeaderSize];

    while (readExact(header, kHeaderSize)) {
        if (std::memcmp(header, kWalMagic, sizeof(kWalMagic)) != 0 ||
            readU16LittleEndian(header + 4) != kWalVersion ||
            static_cast<std::uint8_t>(header[6]) != kFrameBatch) {
            break;
        }

        const std::uint32_t payload_size = readU32(header, 8);
        const std::uint64_t sequence = readU64(header, 12);
        if (payload_size > kMaxPayloadSize) {
            throw CorruptionError("WAL frame payload size is out of range");
        }

        std::string payload(payload_size, '\0');
        if (payload_size > 0 && !readExact(payload.data(), payload_size)) {
            break;
        }

        char crc_bytes[kCrcSize];
        if (!readExact(crc_bytes, kCrcSize)) {
            break;
        }
        const std::uint32_t stored_crc = readU32(crc_bytes, 0);
        std::uint32_t actual_crc = crc32Update(0xffffffffU, header, kHeaderSize);
        actual_crc = crc32Update(actual_crc, payload.data(), payload.size());
        actual_crc = crc32Finish(actual_crc);
        if (stored_crc != actual_crc) {
            break;
        }

        visitor(sequence, payload);
        valid_end += kHeaderSize + static_cast<std::uint64_t>(payload_size) + kCrcSize;
        last_sequence_ = sequence;
        next_sequence_ = sequence + 1;
        ++frames;
    }

    struct stat file_status{};
    if (::fstat(fd_, &file_status) != 0) {
        throw StorageError(errnoMessage("cannot stat WAL"));
    }
    const std::uint64_t file_size = static_cast<std::uint64_t>(file_status.st_size);
    if (valid_end != file_size) {
        if (::ftruncate(fd_, static_cast<off_t>(valid_end)) != 0) {
            throw StorageError(errnoMessage("cannot discard torn WAL tail"));
        }
    }

    if (::lseek(fd_, 0, SEEK_END) == -1) {
        throw StorageError(errnoMessage("cannot seek WAL end"));
    }
    bytes_ = static_cast<std::uint64_t>(valid_end);
    frame_count_ = frames;
}

void WalLog::resetAfterCheckpoint() {
    if (::ftruncate(fd_, 0) != 0) {
        throw StorageError(errnoMessage("cannot truncate WAL after checkpoint"));
    }
    if (::lseek(fd_, 0, SEEK_SET) == -1) {
        throw StorageError(errnoMessage("cannot rewind WAL after checkpoint"));
    }
    bytes_ = 0;
    frame_count_ = 0;
    next_sequence_ = last_sequence_ + 1;
}

void WalLog::sync() {
    if (fd_ >= 0 && ::fsync(fd_) != 0) {
        throw StorageError(errnoMessage("WAL sync failed"));
    }
}

void WalLog::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

}  // namespace gpi::detail
