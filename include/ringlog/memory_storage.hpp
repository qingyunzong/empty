#pragma once

#include "ringlog/storage.hpp"

#include <mutex>
#include <vector>

namespace ringlog {

class MemoryStorage final : public IStorage {
public:
    explicit MemoryStorage(std::uint64_t size);
    explicit MemoryStorage(std::shared_ptr<std::vector<std::uint8_t>> bytes);

    std::uint64_t size() const override;
    void read_at(std::uint64_t offset, void* destination, std::uint64_t length) const override;
    void write_at(std::uint64_t offset, const void* source, std::uint64_t length) override;
    void sync() override;

    const std::shared_ptr<std::vector<std::uint8_t>>& bytes() const noexcept { return bytes_; }

private:
    std::shared_ptr<std::vector<std::uint8_t>> bytes_;
    mutable std::mutex mutex_;
};

} // namespace ringlog
