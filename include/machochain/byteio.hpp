#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "machochain/error.hpp"
#include "machochain/span.hpp"

namespace machochain {

// Bounds-checked little-endian cursor over a read-only byte buffer.
// Every access is validated against the buffer end; violations throw Error.
class ByteReader {
public:
    ByteReader(const uint8_t* data, std::size_t size)
        : cursor_(data), end_(data + size), base_(data) {}

    explicit ByteReader(ByteSpan bytes)
        : cursor_(bytes.data()),
          end_(bytes.data() + bytes.size()),
          base_(bytes.data()) {}

    std::size_t size() const { return static_cast<std::size_t>(end_ - base_); }
    std::size_t offset() const { return static_cast<std::size_t>(cursor_ - base_); }
    std::size_t remaining() const { return static_cast<std::size_t>(end_ - cursor_); }
    bool atEnd() const { return cursor_ >= end_; }

    void seek(std::size_t offset) {
        if (offset > size()) {
            throw Error("ByteReader::seek offset outside buffer");
        }
        cursor_ = base_ + offset;
    }

    void skip(std::size_t count) {
        if (count > remaining()) {
            throw Error("ByteReader::skip past end of buffer");
        }
        cursor_ += count;
    }

    uint8_t u8() {
        if (cursor_ >= end_) {
            throw Error("truncated byte read");
        }
        return *cursor_++;
    }

    uint16_t u16le() {
        const uint8_t b0 = u8();
        const uint8_t b1 = u8();
        return static_cast<uint16_t>(static_cast<uint16_t>(b0) |
                                     (static_cast<uint16_t>(b1) << 8));
    }

    uint32_t u32le() {
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            value |= static_cast<uint32_t>(u8()) << (8 * i);
        }
        return value;
    }

    uint64_t u64le() {
        uint64_t value = 0;
        for (int i = 0; i < 8; ++i) {
            value |= static_cast<uint64_t>(u8()) << (8 * i);
        }
        return value;
    }

    void readBytes(uint8_t* out, std::size_t count) {
        if (count > remaining()) {
            throw Error("truncated byte block read");
        }
        for (std::size_t i = 0; i < count; ++i) {
            out[i] = cursor_[i];
        }
        cursor_ += count;
    }

    // Reads a NUL-terminated UTF-8/ASCII string. The terminator must lie
    // inside the buffer; the returned view aliases the input buffer.
    std::string_view cString() {
        const uint8_t* start = cursor_;
        while (cursor_ < end_ && *cursor_ != 0) {
            ++cursor_;
        }
        if (cursor_ >= end_) {
            throw Error("unterminated C string in trie/chain blob");
        }
        std::string_view result(reinterpret_cast<const char*>(start),
                                static_cast<std::size_t>(cursor_ - start));
        ++cursor_; // consume the NUL
        return result;
    }

    // Returns a bounded sub-reader for the half-open range [offset, offset+size).
    ByteReader subReader(std::size_t offset, std::size_t size) const {
        if (offset > this->size() || size > this->size() - offset) {
            throw Error("sub-reader range outside buffer");
        }
        return ByteReader(base_ + offset, size);
    }

    // Strict ULEB128 decoder for unsigned 64-bit values. Rejects truncated
    // sequences, encodings longer than 10 bytes and any payload that does
    // not fit in 64 bits.
    uint64_t uleb128() {
        uint64_t result = 0;
        unsigned shift = 0;
        for (int index = 0; index < 10; ++index) {
            const uint8_t byte = u8();
            const uint64_t payload = static_cast<uint64_t>(byte) & 0x7Fu;
            if (index == 9) {
                if ((byte & 0x80u) != 0) {
                    throw Error("ULEB128 sequence exceeds 64 bits");
                }
                if ((payload & ~0x1ULL) != 0) {
                    throw Error("ULEB128 value overflows uint64");
                }
                result |= (payload << 63);
                return result;
            }
            result |= (payload << shift);
            if ((byte & 0x80u) == 0) {
                return result;
            }
            shift += 7u;
        }
        throw Error("ULEB128 sequence too long");
    }

private:
    const uint8_t* cursor_;
    const uint8_t* end_;
    const uint8_t* base_;
};

// Little-endian byte writer with ULEB128 support.
class ByteWriter {
public:
    ByteWriter() = default;
    explicit ByteWriter(std::size_t reserveBytes) { buffer_.reserve(reserveBytes); }

    std::size_t size() const { return buffer_.size(); }
    const std::vector<uint8_t>& buffer() const { return buffer_; }
    std::vector<uint8_t> take() { return std::move(buffer_); }
    ByteSpan span() const { return ByteSpan(buffer_.data(), buffer_.size()); }

    void u8(uint8_t value) { buffer_.push_back(value); }

    void u16le(uint16_t value) {
        u8(static_cast<uint8_t>(value & 0xFFu));
        u8(static_cast<uint8_t>((value >> 8) & 0xFFu));
    }

    void u32le(uint32_t value) {
        u8(static_cast<uint8_t>(value & 0xFFu));
        u8(static_cast<uint8_t>((value >> 8) & 0xFFu));
        u8(static_cast<uint8_t>((value >> 16) & 0xFFu));
        u8(static_cast<uint8_t>((value >> 24) & 0xFFu));
    }

    void u64le(uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            u8(static_cast<uint8_t>((value >> (8 * i)) & 0xFFu));
        }
    }

    void writeBytes(const uint8_t* data, std::size_t count) {
        buffer_.insert(buffer_.end(), data, data + count);
    }

    void writeBytes(ByteSpan bytes) {
        writeBytes(bytes.data(), bytes.size());
    }

    void cString(std::string_view value) {
        writeBytes(reinterpret_cast<const uint8_t*>(value.data()), value.size());
        u8(0);
    }

    void uleb128(uint64_t value) {
        while (true) {
            const uint8_t byte = static_cast<uint8_t>(value & 0x7Fu);
            value >>= 7;
            if (value != 0) {
                u8(static_cast<uint8_t>(byte | 0x80u));
            } else {
                u8(byte);
                return;
            }
        }
    }

    void patchU16le(std::size_t at, uint16_t value) {
        if (at + 2 > buffer_.size()) {
            throw Error("patchU16le offset outside writer buffer");
        }
        buffer_[at] = static_cast<uint8_t>(value & 0xFFu);
        buffer_[at + 1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    }

    void patchU32le(std::size_t at, uint32_t value) {
        if (at + 4 > buffer_.size()) {
            throw Error("patchU32le offset outside writer buffer");
        }
        for (int i = 0; i < 4; ++i) {
            buffer_[at + static_cast<std::size_t>(i)] =
                static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
        }
    }

private:
    std::vector<uint8_t> buffer_;
};

// ULEB128 encoded length of a value (used by layout passes).
inline std::size_t uleb128Size(uint64_t value) {
    std::size_t length = 1;
    while (value > 0x7Fu) {
        value >>= 7;
        ++length;
    }
    return length;
}

} // namespace machochain
