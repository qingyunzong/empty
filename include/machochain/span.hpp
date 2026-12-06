#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace machochain {

// Minimal C++17 replacement for std::span<const uint8_t>: a non-owning
// (pointer, length) view over a byte buffer.
class ByteSpan {
public:
    ByteSpan() : data_(nullptr), size_(0) {}

    ByteSpan(const uint8_t* data, std::size_t size) : data_(data), size_(size) {}

    ByteSpan(const std::vector<uint8_t>& bytes)
        : data_(bytes.data()), size_(bytes.size()) {}

    template <std::size_t N>
    explicit ByteSpan(const uint8_t (&array)[N]) : data_(array), size_(N) {}

    const uint8_t* data() const { return data_; }
    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    const uint8_t& operator[](std::size_t index) const { return data_[index]; }

private:
    const uint8_t* data_;
    std::size_t size_;
};

} // namespace machochain
