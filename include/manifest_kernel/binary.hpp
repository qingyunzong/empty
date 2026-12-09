#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace mk {

using Bytes = std::vector<std::uint8_t>;

inline void append_u8(Bytes& output, std::uint8_t value) {
    output.push_back(value);
}

inline void append_u32_le(Bytes& output, std::uint32_t value) {
    output.push_back(static_cast<std::uint8_t>(value & 0xffU));
    output.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffU));
    output.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffU));
    output.push_back(static_cast<std::uint8_t>((value >> 24) & 0xffU));
}

inline void append_u64_le(Bytes& output, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        output.push_back(static_cast<std::uint8_t>((value >> shift) & 0xffULL));
    }
}

inline void put_u32_at(Bytes& output, std::size_t offset, std::uint32_t value) {
    output[offset + 0] = static_cast<std::uint8_t>(value & 0xffU);
    output[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
    output[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xffU);
    output[offset + 3] = static_cast<std::uint8_t>((value >> 24) & 0xffU);
}

inline void put_u64_at(Bytes& output, std::size_t offset, std::uint64_t value) {
    for (int index = 0; index < 8; ++index) {
        output[offset + index] =
            static_cast<std::uint8_t>((value >> (8 * index)) & 0xffULL);
    }
}

inline void append_bytes(Bytes& output, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    output.insert(output.end(), bytes, bytes + size);
}

inline std::uint32_t load_u32_le(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

inline std::uint64_t load_u64_le(const std::uint8_t* data) {
    std::uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(data[index]) << (8 * index);
    }
    return value;
}

class ByteReader {
public:
    explicit ByteReader(std::span<const std::uint8_t> data) : data_(data) {}

    std::size_t position() const noexcept { return position_; }
    std::size_t remaining() const noexcept { return data_.size() - position_; }

    bool read_u8(std::uint8_t& value) {
        if (remaining() < 1) return false;
        value = data_[position_++];
        return true;
    }

    bool read_u32(std::uint32_t& value) {
        if (remaining() < 4) return false;
        value = load_u32_le(data_.data() + position_);
        position_ += 4;
        return true;
    }

    bool read_u64(std::uint64_t& value) {
        if (remaining() < 8) return false;
        value = load_u64_le(data_.data() + position_);
        position_ += 8;
        return true;
    }

    bool read_bytes(std::size_t length, std::span<const std::uint8_t>& output) {
        if (remaining() < length) return false;
        output = data_.subspan(position_, length);
        position_ += length;
        return true;
    }

    bool read_string(std::uint32_t length, std::string& output) {
        std::span<const std::uint8_t> bytes;
        if (!read_bytes(length, bytes)) return false;
        output.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return true;
    }

private:
    std::span<const std::uint8_t> data_;
    std::size_t position_ = 0;
};

}  // namespace mk
