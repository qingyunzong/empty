#include "dm_snapshot/byte_device.hpp"

#include <cstring>
#include <filesystem>
#include <stdexcept>

namespace dmsnap {

MemoryByteDevice::MemoryByteDevice(std::size_t byte_size) : data_(byte_size, 0) {}

void MemoryByteDevice::readBytes(std::size_t offset, void* destination,
                                 std::size_t length) {
    if (offset > data_.size() || length > data_.size() - offset) {
        throw std::out_of_range("MemoryByteDevice read outside device bounds");
    }
    std::memcpy(destination, data_.data() + offset, length);
}

void MemoryByteDevice::writeBytes(std::size_t offset, const void* source,
                                  std::size_t length) {
    if (offset > data_.size() || length > data_.size() - offset) {
        throw std::out_of_range("MemoryByteDevice write outside device bounds");
    }
    std::memcpy(data_.data() + offset, source, length);
}

std::unique_ptr<FileByteDevice> FileByteDevice::create(
    const std::string& path, std::size_t capacity_bytes) {
    {
        std::ofstream touch(path, std::ios::binary | std::ios::trunc);
        if (!touch) {
            throw std::runtime_error("cannot create COW/origin file: " + path);
        }
    }
    std::error_code ec;
    std::filesystem::resize_file(path, capacity_bytes, ec);
    if (ec) {
        throw std::runtime_error("cannot size file " + path + ": " + ec.message());
    }
    return std::unique_ptr<FileByteDevice>(
        new FileByteDevice(path, capacity_bytes, true));
}

std::unique_ptr<FileByteDevice> FileByteDevice::openExisting(
    const std::string& path) {
    std::error_code ec;
    auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        throw std::runtime_error("cannot open file " + path + ": " + ec.message());
    }
    return std::unique_ptr<FileByteDevice>(
        new FileByteDevice(path, static_cast<std::size_t>(size), false));
}

FileByteDevice::FileByteDevice(std::string path, std::size_t capacity_bytes,
                                bool create_new)
    : path_(std::move(path)), size_(capacity_bytes) {
    (void)create_new;  // create() already truncated/sized the file
    const std::ios::openmode mode =
        std::ios::binary | std::ios::in | std::ios::out;
    stream_.open(path_, mode);
    if (!stream_) {
        throw std::runtime_error("cannot open device file: " + path_);
    }
}

FileByteDevice::~FileByteDevice() {
    close();
}

void FileByteDevice::close() {
    if (stream_.is_open()) {
        stream_.flush();
        stream_.close();
    }
}

void FileByteDevice::flush() {
    if (stream_.is_open()) {
        stream_.flush();
    }
}

void FileByteDevice::readBytes(std::size_t offset, void* destination,
                               std::size_t length) {
    stream_.clear();
    stream_.seekg(static_cast<std::streamoff>(offset));
    if (!stream_) {
        std::memset(destination, 0, length);
        return;
    }
    stream_.read(static_cast<char*>(destination),
                 static_cast<std::streamsize>(length));
    const std::streamsize got = stream_.gcount();
    if (got < static_cast<std::streamsize>(length)) {
        // Short read (e.g. image truncated after a crash): treat the missing
        // tail as zero bytes so metadata scans stay well-defined.
        std::memset(static_cast<std::uint8_t*>(destination) + got, 0,
                    static_cast<std::size_t>(length - got));
        stream_.clear();
    }
}

void FileByteDevice::writeBytes(std::size_t offset, const void* source,
                                std::size_t length) {
    stream_.clear();
    stream_.seekp(static_cast<std::streamoff>(offset));
    if (!stream_) {
        throw std::runtime_error("seek failed on device file: " + path_);
    }
    stream_.write(static_cast<const char*>(source),
                  static_cast<std::streamsize>(length));
    if (!stream_) {
        throw std::runtime_error("write failed on device file: " + path_);
    }
    if (offset + length > size_) {
        size_ = offset + length;
    }
}

}  // namespace dmsnap
