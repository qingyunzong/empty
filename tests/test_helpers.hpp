// SPDX-License-Identifier: MIT
#pragma once

#include "skmap/types.hpp"

#include <string>
#include <vector>

namespace skmap_test {

inline skmap::ByteView view(const std::string& text) {
    return skmap::ByteView(reinterpret_cast<const skmap::Byte*>(text.data()), text.size());
}

inline std::string to_string(const std::vector<skmap::Byte>& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

inline std::vector<skmap::Byte> to_bytes(const std::string& text) {
    const auto* begin = reinterpret_cast<const skmap::Byte*>(text.data());
    return std::vector<skmap::Byte>(begin, begin + text.size());
}

} // namespace skmap_test
