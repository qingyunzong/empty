#include "drbdal/storage.hpp"

#include "drbdal/types.hpp"

#include <cstring>

namespace drbdal {

uint64_t alStorageSize(uint32_t ring_slots) {
    return static_cast<uint64_t>(kAlHeaderSize) +
           static_cast<uint64_t>(ring_slots) *
               static_cast<uint64_t>(kAlRecordSize);
}

MemoryAlStorage::MemoryAlStorage(uint64_t capacity_bytes)
    : data_(static_cast<std::size_t>(capacity_bytes), 0u) {}

void MemoryAlStorage::read(uint64_t offset, uint8_t* buffer,
                           std::size_t length) {
    if (offset > data_.size() ||
        length > data_.size() - static_cast<std::size_t>(offset)) {
        throw AlError(AlStatus::IoError, "memory storage read out of bounds");
    }
    std::memcpy(buffer, data_.data() + offset, length);
}

void MemoryAlStorage::write(uint64_t offset, const uint8_t* buffer,
                            std::size_t length) {
    if (offset > data_.size() ||
        length > data_.size() - static_cast<std::size_t>(offset)) {
        throw AlError(AlStatus::IoError, "memory storage write out of bounds");
    }
    std::memcpy(data_.data() + offset, buffer, length);
}

void MemoryAlStorage::flush() {}

uint64_t MemoryAlStorage::capacity() const {
    return static_cast<uint64_t>(data_.size());
}

void MemoryAlStorage::truncateTail(uint64_t length) {
    if (length > static_cast<uint64_t>(data_.size())) {
        throw AlError(AlStatus::InvalidArgument, "truncate beyond storage");
    }
    data_.resize(data_.size() - static_cast<std::size_t>(length));
}

FileAlStorage::FileAlStorage(std::fstream file, uint64_t capacity)
    : file_(std::move(file)), capacity_(capacity) {}

FileAlStorage FileAlStorage::create(const std::string& path,
                                    uint32_t ring_slots) {
    if (ring_slots == 0u) {
        throw AlError(AlStatus::InvalidArgument, "ring must have >= 1 slot");
    }
    std::fstream file(path, std::ios::binary | std::ios::in |
                                 std::ios::out | std::ios::trunc);
    if (!file) {
        throw AlError(AlStatus::IoError, "cannot create AL file: " + path);
    }
    const uint64_t size = alStorageSize(ring_slots);
    file.seekp(static_cast<std::streamoff>(size - 1u));
    file.write("", 1);
    file.flush();
    if (!file) {
        throw AlError(AlStatus::IoError, "cannot size AL file: " + path);
    }
    return FileAlStorage(std::move(file), size);
}

FileAlStorage FileAlStorage::open(const std::string& path) {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    if (!file) {
        throw AlError(AlStatus::IoError, "cannot open AL file: " + path);
    }
    file.seekg(0, std::ios::end);
    const std::streamoff end = file.tellg();
    if (end < static_cast<std::streamoff>(kAlHeaderSize)) {
        throw AlError(AlStatus::CorruptLog, "AL file too small");
    }
    return FileAlStorage(std::move(file), static_cast<uint64_t>(end));
}

void FileAlStorage::read(uint64_t offset, uint8_t* buffer, std::size_t length) {
    file_.seekg(static_cast<std::streamoff>(offset));
    file_.read(reinterpret_cast<char*>(buffer),
               static_cast<std::streamsize>(length));
    if (file_.gcount() != static_cast<std::streamsize>(length)) {
        throw AlError(AlStatus::IoError, "short read from AL file");
    }
}

void FileAlStorage::write(uint64_t offset, const uint8_t* buffer,
                          std::size_t length) {
    file_.seekp(static_cast<std::streamoff>(offset));
    file_.write(reinterpret_cast<const char*>(buffer),
                static_cast<std::streamsize>(length));
    if (!file_) {
        throw AlError(AlStatus::IoError, "write to AL file failed");
    }
}

void FileAlStorage::flush() {
    file_.flush();
}

uint64_t FileAlStorage::capacity() const {
    return capacity_;
}

}  // namespace drbdal
