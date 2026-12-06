#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "hammer2/error.hpp"

namespace hammer2 {

class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;

    virtual std::uint64_t capacity() const noexcept = 0;
    virtual void read(std::uint64_t offset, std::uint8_t* buffer, std::size_t length) const = 0;
    virtual void write(std::uint64_t offset, const std::uint8_t* buffer, std::size_t length) = 0;
    virtual void flush() {}
};

class MemoryBlockDevice final : public IBlockDevice {
public:
    explicit MemoryBlockDevice(std::uint64_t capacity)
        : bytes_(static_cast<std::size_t>(capacity), 0) {
        if (capacity > static_cast<std::uint64_t>(bytes_.max_size())) {
            throw Hammer2Error("requested memory block device is too large");
        }
    }

    std::uint64_t capacity() const noexcept override {
        return static_cast<std::uint64_t>(bytes_.size());
    }

    void read(std::uint64_t offset, std::uint8_t* buffer, std::size_t length) const override {
        check_range(offset, length);
        std::memcpy(buffer, bytes_.data() + static_cast<std::size_t>(offset), length);
    }

    void write(std::uint64_t offset, const std::uint8_t* buffer, std::size_t length) override {
        check_range(offset, length);
        std::memcpy(bytes_.data() + static_cast<std::size_t>(offset), buffer, length);
    }

    void corrupt(std::uint64_t offset, std::size_t length, std::uint8_t value) {
        check_range(offset, length);
        std::memset(bytes_.data() + static_cast<std::size_t>(offset), value, length);
    }

    void flip_bits(std::uint64_t offset, std::size_t length, std::uint8_t mask) {
        check_range(offset, length);
        for (std::size_t index = 0; index < length; ++index) {
            bytes_[static_cast<std::size_t>(offset) + index] ^= mask;
        }
    }

private:
    void check_range(std::uint64_t offset, std::size_t length) const {
        const std::uint64_t end = offset + static_cast<std::uint64_t>(length);
        if (end < offset || end > static_cast<std::uint64_t>(bytes_.size())) {
            throw Hammer2Error("block device access outside of configured capacity");
        }
    }

    std::vector<std::uint8_t> bytes_;
};

} // namespace hammer2
