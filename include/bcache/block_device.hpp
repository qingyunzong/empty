#pragma once

#include "bcache/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace bcache {

class BlockBackingDevice {
public:
    virtual ~BlockBackingDevice() = default;

    virtual uint64_t size_bytes() const = 0;
    virtual void write_bytes(uint64_t byte_offset, const uint8_t* data, size_t size) = 0;
    virtual void read_bytes(uint64_t byte_offset, uint8_t* output, size_t size) const = 0;
};

class MemoryBackingDevice final : public BlockBackingDevice {
public:
    explicit MemoryBackingDevice(uint64_t size_bytes) : storage_(static_cast<size_t>(size_bytes), 0) {
        if (size_bytes == 0) {
            throw BcacheError("backing device size must be positive");
        }
    }

    uint64_t size_bytes() const override {
        return static_cast<uint64_t>(storage_.size());
    }

    void write_bytes(uint64_t byte_offset, const uint8_t* data, size_t size) override {
        if (data == nullptr && size != 0) {
            throw BcacheError("null backing write buffer");
        }
        const uint64_t finish = byte_offset + static_cast<uint64_t>(size);
        if (finish > static_cast<uint64_t>(storage_.size())) {
            throw BcacheError("backing write out of range");
        }
        std::copy(data, data + size, storage_.begin() + static_cast<std::ptrdiff_t>(byte_offset));
    }

    void read_bytes(uint64_t byte_offset, uint8_t* output, size_t size) const override {
        if (output == nullptr && size != 0) {
            throw BcacheError("null backing read buffer");
        }
        const uint64_t finish = byte_offset + static_cast<uint64_t>(size);
        if (finish > static_cast<uint64_t>(storage_.size())) {
            throw BcacheError("backing read out of range");
        }
        std::copy(storage_.begin() + static_cast<std::ptrdiff_t>(byte_offset),
                 storage_.begin() + static_cast<std::ptrdiff_t>(byte_offset + size),
                 output);
    }

    const std::vector<uint8_t>& bytes() const noexcept {
        return storage_;
    }

private:
    std::vector<uint8_t> storage_;
};

} // namespace bcache
