#ifndef LTO_ARCHIVE_WIRE_HPP
#define LTO_ARCHIVE_WIRE_HPP

#include "lto_archive/errors.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <array>
#include <string>
#include <vector>

namespace lto_archive {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint32_t kIndexMagic = 0x3149544Cu;   // "LTI1" in little-endian
constexpr std::uint32_t kFilemarkMagic = 0x4D46544Cu; // "LTFM" in little-endian
constexpr std::uint16_t kWireFormatVersion = 1;
constexpr std::size_t kIndexFixedHeaderSize = 48;
constexpr std::size_t kIndexLengthOffset = 32;
constexpr std::size_t kIndexCrcOffset = 44;

inline void writeU16At(Bytes& out, std::size_t offset, std::uint16_t value) {
    out[offset] = static_cast<std::uint8_t>(value & 0xFFu);
    out[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

inline void writeU32At(Bytes& out, std::size_t offset, std::uint32_t value) {
    out[offset] = static_cast<std::uint8_t>(value & 0xFFu);
    out[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    out[offset + 2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    out[offset + 3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

inline void writeU64At(Bytes& out, std::size_t offset, std::uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) {
        out[offset + i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
    }
}

inline std::uint16_t readU16At(const Bytes& in, std::size_t offset) {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(in[offset]) |
        (static_cast<std::uint16_t>(in[offset + 1]) << 8));
}

inline std::uint32_t readU32At(const Bytes& in, std::size_t offset) {
    return static_cast<std::uint32_t>(in[offset]) |
           (static_cast<std::uint32_t>(in[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(in[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(in[offset + 3]) << 24);
}

inline std::uint64_t readU64At(const Bytes& in, std::size_t offset) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(in[offset + i]) << (8 * i);
    }
    return value;
}

inline std::uint32_t crc32Checksum(const std::uint8_t* data, std::size_t length) {
    static const std::array<std::uint32_t, 256> table = []() {
        std::array<std::uint32_t, 256> entries{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t crc = i;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1u) != 0 ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
            }
            entries[i] = crc;
        }
        return entries;
    }();

    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < length; ++i) {
        crc = (crc >> 8) ^ table[(crc ^ static_cast<std::uint32_t>(data[i])) & 0xFFu];
    }
    return crc ^ 0xFFFFFFFFu;
}

class WireWriter {
public:
    void writeU8(std::uint8_t value) {
        out_.push_back(value);
    }

    void writeU16(std::uint16_t value) {
        const std::size_t offset = out_.size();
        out_.resize(offset + 2);
        writeU16At(out_, offset, value);
    }

    void writeU32(std::uint32_t value) {
        const std::size_t offset = out_.size();
        out_.resize(offset + 4);
        writeU32At(out_, offset, value);
    }

    void writeU64(std::uint64_t value) {
        const std::size_t offset = out_.size();
        out_.resize(offset + 8);
        writeU64At(out_, offset, value);
    }

    void writeBytes(const Bytes& value) {
        writeU32(static_cast<std::uint32_t>(value.size()));
        out_.insert(out_.end(), value.begin(), value.end());
    }

    void writeString(const std::string& value) {
        writeU32(static_cast<std::uint32_t>(value.size()));
        const auto* begin = reinterpret_cast<const std::uint8_t*>(value.data());
        out_.insert(out_.end(), begin, begin + value.size());
    }

    const Bytes& data() const {
        return out_;
    }

    Bytes release() {
        return std::move(out_);
    }

private:
    Bytes out_;
};

class WireReader {
public:
    explicit WireReader(const Bytes& data) : data_(data) {}

    std::uint8_t readU8() {
        ensure(1);
        return data_[position_++];
    }

    std::uint16_t readU16() {
        ensure(2);
        const std::uint16_t value = readU16At(data_, position_);
        position_ += 2;
        return value;
    }

    std::uint32_t readU32() {
        ensure(4);
        const std::uint32_t value = readU32At(data_, position_);
        position_ += 4;
        return value;
    }

    std::uint64_t readU64() {
        ensure(8);
        const std::uint64_t value = readU64At(data_, position_);
        position_ += 8;
        return value;
    }

    Bytes readBytes() {
        const std::uint32_t length = readU32();
        ensure(static_cast<std::size_t>(length));
        Bytes value(static_cast<std::size_t>(length));
        std::memcpy(value.data(), data_.data() + position_, static_cast<std::size_t>(length));
        position_ += static_cast<std::size_t>(length);
        return value;
    }

    std::string readString() {
        const std::uint32_t length = readU32();
        ensure(static_cast<std::size_t>(length));
        std::string value(
            reinterpret_cast<const char*>(data_.data() + position_),
            static_cast<std::size_t>(length));
        position_ += static_cast<std::size_t>(length);
        return value;
    }

    bool atEnd() const {
        return position_ == data_.size();
    }

private:
    void ensure(std::size_t required) const {
        if (required > data_.size() || position_ > data_.size() - required) {
            throw FormatError("truncated or malformed wire record");
        }
    }

    const Bytes& data_;
    std::size_t position_ = 0;
};

} // namespace lto_archive

#endif
