#include "ringlog/memory_storage.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace ringlog {

MemoryStorage::MemoryStorage(std::uint64_t size)
    : bytes_(std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(size), 0)) {}

MemoryStorage::MemoryStorage(std::shared_ptr<std::vector<std::uint8_t>> bytes)
    : bytes_(std::move(bytes)) {
    if (!bytes_) {
        throw std::invalid_argument("MemoryStorage requires a non-null byte vector");
    }
}

std::uint64_t MemoryStorage::size() const {
    std::lock_guard lock(mutex_);
    return static_cast<std::uint64_t>(bytes_->size());
}

void MemoryStorage::read_at(std::uint64_t offset, void* destination,
                           std::uint64_t length) const {
    std::lock_guard lock(mutex_);
    if (offset > bytes_->size() || length > bytes_->size() - offset) {
        throw std::out_of_range("memory storage read exceeds buffer");
    }
    std::memcpy(destination, bytes_->data() + offset, static_cast<std::size_t>(length));
}

void MemoryStorage::write_at(std::uint64_t offset, const void* source,
                            std::uint64_t length) {
    std::lock_guard lock(mutex_);
    if (offset > bytes_->size() || length > bytes_->size() - offset) {
        throw std::out_of_range("memory storage write exceeds buffer");
    }
    std::memcpy(bytes_->data() + offset, source, static_cast<std::size_t>(length));
}

void MemoryStorage::sync() {}

} // namespace ringlog
