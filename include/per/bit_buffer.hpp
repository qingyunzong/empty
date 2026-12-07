#pragma once

#include "per/error.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace per {

// Bit-level writer with PER's most-significant-bit-first ordering.
//
// Bits are packed into octets with the first written bit in the high-order
// position of the first octet (ITU-T X.691 bit numbering). `alignToOctet()`
// inserts zero padding until the next bit is on an octet boundary; it is a
// no-op when the writer is already aligned. `finish()` flushes the final
// partial octet with zero padding, so every produced encoding is a multiple
// of eight bits as required by X.691 7.9.
class BitWriter {
public:
    BitWriter() = default;

    void writeBit(bool bit) {
        accumulator_ = static_cast<uint8_t>((accumulator_ << 1) | (bit ? 1u : 0u));
        if (++bits_in_octet_ == 8) {
            bytes_.push_back(accumulator_);
            accumulator_ = 0;
            bits_in_octet_ = 0;
        }
    }

    // Writes the low `width` bits of `value`, MSB first. `width` may be 0.
    void writeBits(uint64_t value, unsigned width) {
        if (width == 0) {
            return;
        }
        if (width > 64) {
            throw PerError("BitWriter::writeBits: width exceeds 64 bits");
        }
        for (int bit_index = static_cast<int>(width) - 1; bit_index >= 0; --bit_index) {
            writeBit(static_cast<bool>((value >> bit_index) & 1ULL));
        }
    }

    // Writes a sequence of whole octets as 8-bit groups at the current bit
    // position (they may straddle octet boundaries in an unaligned stream).
    void writeOctets(const uint8_t* data, std::size_t count) {
        if (data == nullptr && count != 0) {
            throw PerError("BitWriter::writeOctets: null data");
        }
        for (std::size_t i = 0; i < count; ++i) {
            writeBits(data[i], 8);
        }
    }

    void writeOctets(const std::vector<uint8_t>& data) {
        writeOctets(data.data(), data.size());
    }

    // Inserts zero padding bits up to the next octet boundary.
    void alignToOctet() {
        while (bits_in_octet_ != 0) {
            writeBit(false);
        }
    }

    std::size_t bitPosition() const {
        return bytes_.size() * 8 + bits_in_octet_;
    }

    bool octetAligned() const {
        return bits_in_octet_ == 0;
    }

    // Returns the accumulated octets after zero-padding the final partial one.
    std::vector<uint8_t> finish() {
        alignToOctet();
        return bytes_;
    }

    // Returns the accumulated octets without copying; the writer is reset.
    std::vector<uint8_t> takeBytes() {
        alignToOctet();
        std::vector<uint8_t> result;
        result.swap(bytes_);
        accumulator_ = 0;
        bits_in_octet_ = 0;
        return result;
    }

    const std::vector<uint8_t>& bytes() const {
        return bytes_;
    }

private:
    std::vector<uint8_t> bytes_;
    uint8_t accumulator_ = 0;
    unsigned bits_in_octet_ = 0;
};

// Bit-level reader over an immutable octet buffer, matching BitWriter ordering.
// Every read past the end of the buffer throws PerError, which is the kernel's
// primary truncated-stream defence.
class BitReader {
public:
    explicit BitReader(const std::vector<uint8_t>& data)
        : data_(data), total_bits_(data.size() * 8u) {}

    bool readBit() {
        if (bit_position_ >= total_bits_) {
            throw PerError("PER decode: truncated bit stream while reading bit");
        }
        const std::size_t octet_index = bit_position_ >> 3;
        const unsigned bit_in_octet = static_cast<unsigned>(bit_position_ & 7u);
        const uint8_t octet = data_[octet_index];
        const bool value = static_cast<bool>((octet >> (7 - bit_in_octet)) & 1u);
        ++bit_position_;
        return value;
    }

    uint64_t readBits(unsigned width) {
        if (width == 0) {
            return 0;
        }
        if (width > 64) {
            throw PerError("BitReader::readBits: width exceeds 64 bits");
        }
        uint64_t value = 0;
        for (unsigned i = 0; i < width; ++i) {
            value = (value << 1) | (readBit() ? 1ULL : 0ULL);
        }
        return value;
    }

    // Skips the remaining bits of the current octet (alignment padding).
    void alignToOctet() {
        const std::size_t remainder = bit_position_ & 7u;
        if (remainder != 0) {
            const std::size_t skip = 8 - remainder;
            if (bit_position_ + skip > total_bits_) {
                throw PerError("PER decode: alignment padding crosses end of stream");
            }
            bit_position_ += skip;
        }
    }

    void skipBits(std::size_t count) {
        if (count > remainingBits()) {
            throw PerError("PER decode: skip exceeds remaining stream");
        }
        bit_position_ += count;
    }

    // Reads `count` octets as 8-bit groups at the current bit position.
    std::vector<uint8_t> readOctets(std::size_t count) {
        std::vector<uint8_t> result(count);
        for (std::size_t i = 0; i < count; ++i) {
            result[i] = static_cast<uint8_t>(readBits(8));
        }
        return result;
    }

    std::size_t bitPosition() const { return bit_position_; }
    std::size_t totalBits() const { return total_bits_; }
    std::size_t remainingBits() const { return total_bits_ - bit_position_; }
    bool exhausted() const { return bit_position_ >= total_bits_; }

    // Ensures every unread bit is zero padding up to the end of the buffer.
    // Used after decoding a complete top-level value or an open-type payload.
    void checkZeroPaddingToEnd() {
        while (bit_position_ < total_bits_) {
            if (readBit()) {
                throw PerError("PER decode: unexpected non-zero trailing bits");
            }
        }
    }

private:
    const std::vector<uint8_t>& data_;
    std::size_t bit_position_ = 0;
    std::size_t total_bits_;
};

}  // namespace per
