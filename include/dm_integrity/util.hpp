#pragma once

#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace dm_integrity {

inline std::string hex_encode(const uint8_t* data, size_t length) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.resize(length * 2u);
    for (size_t i = 0; i < length; ++i) {
        out[2 * i] = kDigits[(data[i] >> 4) & 0x0fu];
        out[2 * i + 1] = kDigits[data[i] & 0x0fu];
    }
    return out;
}

inline std::string hex_encode(const std::vector<uint8_t>& bytes) {
    return hex_encode(bytes.data(), bytes.size());
}

inline std::vector<uint8_t> hex_decode(const std::string& text) {
    std::vector<uint8_t> out;
    if ((text.size() % 2u) != 0u) {
        return out;
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < text.size(); i += 2) {
        int high = nibble(text[i]);
        int low = nibble(text[i + 1]);
        if (high < 0 || low < 0) {
            return {};
        }
        out.push_back(static_cast<uint8_t>((high << 4) | low));
    }
    return out;
}

inline std::string to_string_u64(uint64_t value) {
    std::ostringstream oss;
    oss << value;
    return oss.str();
}

// Deterministic fill pattern used by tests and examples.
inline void fill_pattern(uint8_t* buffer, size_t length, uint8_t seed) {
    for (size_t i = 0; i < length; ++i) {
        buffer[i] = static_cast<uint8_t>(static_cast<unsigned>(seed) +
                                         static_cast<unsigned>(i) * 31u +
                                         static_cast<unsigned>((i >> 8) & 0xffu) * 7u);
    }
}

}  // namespace dm_integrity
