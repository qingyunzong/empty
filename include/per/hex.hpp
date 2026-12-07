#pragma once

#include "per/error.hpp"

#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace per {

inline std::string toHex(const std::vector<uint8_t>& data, bool spaced = true) {
    static const char digits[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(data.size() * (spaced ? 3 : 2));
    for (std::size_t i = 0; i < data.size(); ++i) {
        if (i != 0 && spaced) {
            result.push_back(' ');
        }
        result.push_back(digits[(data[i] >> 4) & 0x0F]);
        result.push_back(digits[data[i] & 0x0F]);
    }
    return result;
}

// Parses a hex string with optional whitespace and "0x" prefixes.
inline std::vector<uint8_t> parseHex(const std::string& text) {
    std::vector<uint8_t> result;
    int high_nibble = -1;
    auto nibble_value = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    for (char ch : text) {
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
            continue;
        }
        if (ch == 'x' || ch == 'X') {
            continue;  // tolerate "0x" prefix
        }
        const int nibble = nibble_value(ch);
        if (nibble < 0) {
            throw PerError(std::string("parseHex: invalid hex character '") + ch + "'");
        }
        if (high_nibble < 0) {
            high_nibble = nibble;
        } else {
            result.push_back(static_cast<uint8_t>((high_nibble << 4) | nibble));
            high_nibble = -1;
        }
    }
    if (high_nibble >= 0) {
        throw PerError("parseHex: odd number of hex digits");
    }
    return result;
}

}  // namespace per
