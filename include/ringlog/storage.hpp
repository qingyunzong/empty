#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace ringlog {

class IStorage {
public:
    virtual ~IStorage() = default;

    virtual std::uint64_t size() const = 0;
    virtual void read_at(std::uint64_t offset, void* destination, std::uint64_t length) const = 0;
    virtual void write_at(std::uint64_t offset, const void* source, std::uint64_t length) = 0;
    virtual void sync() = 0;
};

using StorageFactory =
    std::function<std::unique_ptr<IStorage>(std::uint32_t segment_id, std::uint64_t capacity)>;

} // namespace ringlog
