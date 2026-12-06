#pragma once

#include <cstdint>
#include <stdexcept>
#include <vector>

namespace tsindex::varint {

// Unsigned LEB128 (a.k.a. Varint) encoder.
inline void EncodeU64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    while (value >= 0x80U) {
        out.push_back(static_cast<std::uint8_t>((value & 0x7FU) | 0x80U));
        value >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(value & 0x7FU));
}

// Decode one unsigned LEB128 value and advance the pointer. Throws on truncation
// or on a 64-bit overflow.
inline std::uint64_t DecodeU64(const std::uint8_t*& ptr,
                               const std::uint8_t* end) {
    std::uint64_t result = 0;
    int shift = 0;
    while (true) {
        if (ptr >= end) {
            throw std::runtime_error("tsindex: truncated varint block");
        }
        const std::uint8_t byte = *ptr++;
        if (shift >= 63) {
            if ((byte & 0x80U) != 0 || (byte & 0x7FU) > 1U) {
                throw std::runtime_error("tsindex: varint overflow");
            }
            result |= static_cast<std::uint64_t>(byte & 0x7FU) << 63;
            return result;
        }
        result |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
        if ((byte & 0x80U) == 0) {
            return result;
        }
        shift += 7;
    }
}

inline std::size_t EncodedSizeU64(std::uint64_t value) {
    std::size_t size = 1;
    while (value >= 0x80U) {
        ++size;
        value >>= 7;
    }
    return size;
}

}  // namespace tsindex::varint
