#include "autopath/ip.hpp"

#include <cstdio>
#include <sstream>
#include <vector>

namespace autopath {
namespace {

bool all_digits(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool parse_ipv4(std::string_view text, std::array<std::uint8_t, 4>& out) {
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (true) {
        const std::size_t dot = text.find('.', start);
        if (dot == std::string_view::npos) {
            parts.push_back(text.substr(start));
            break;
        }
        parts.push_back(text.substr(start, dot - start));
        start = dot + 1;
    }
    if (parts.size() != 4) {
        return false;
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (!all_digits(parts[i]) || parts[i].size() > 3) {
            return false;
        }
        unsigned value = 0;
        for (char c : parts[i]) {
            value = value * 10U + static_cast<unsigned>(c - '0');
        }
        if (value > 255U) {
            return false;
        }
        out[i] = static_cast<std::uint8_t>(value);
    }
    return true;
}

bool hex_value(char c, std::uint16_t& value) {
    if (c >= '0' && c <= '9') {
        value = static_cast<std::uint16_t>(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        value = static_cast<std::uint16_t>(c - 'a' + 10);
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        value = static_cast<std::uint16_t>(c - 'A' + 10);
        return true;
    }
    return false;
}

bool parse_hex_group(std::string_view text, std::uint16_t& out) {
    if (text.empty() || text.size() > 4) {
        return false;
    }
    std::uint16_t value = 0;
    for (char c : text) {
        std::uint16_t digit = 0;
        if (!hex_value(c, digit)) {
            return false;
        }
        value = static_cast<std::uint16_t>((value << 4) | digit);
    }
    out = value;
    return true;
}

bool parse_v6_side(std::string_view side, std::vector<std::uint16_t>& groups) {
    if (side.empty()) {
        return true;
    }
    std::vector<std::string_view> tokens;
    std::size_t start = 0;
    while (true) {
        const std::size_t colon = side.find(':', start);
        if (colon == std::string_view::npos) {
            tokens.push_back(side.substr(start));
            break;
        }
        tokens.push_back(side.substr(start, colon - start));
        start = colon + 1;
    }

    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const std::string_view token = tokens[i];
        if (token.empty()) {
            return false;
        }
        if (token.find('.') != std::string_view::npos) {
            if (i + 1 != tokens.size()) {
                return false;
            }
            std::array<std::uint8_t, 4> v4{};
            if (!parse_ipv4(token, v4)) {
                return false;
            }
            groups.push_back(static_cast<std::uint16_t>(
                (static_cast<std::uint16_t>(v4[0]) << 8) | v4[1]));
            groups.push_back(static_cast<std::uint16_t>(
                (static_cast<std::uint16_t>(v4[2]) << 8) | v4[3]));
            continue;
        }
        std::uint16_t group = 0;
        if (!parse_hex_group(token, group)) {
            return false;
        }
        groups.push_back(group);
    }
    return true;
}

bool parse_ipv6(std::string_view text, std::array<std::uint8_t, 16>& out) {
    if (text.find('%') != std::string_view::npos) {
        return false;
    }
    const std::size_t double_colon = text.find("::");
    std::vector<std::uint16_t> groups;

    if (double_colon == std::string_view::npos) {
        if (!parse_v6_side(text, groups) || groups.size() != 8) {
            return false;
        }
    } else {
        if (text.find("::", double_colon + 2) != std::string_view::npos) {
            return false;
        }
        const std::string_view left = text.substr(0, double_colon);
        const std::string_view right = text.substr(double_colon + 2);
        std::vector<std::uint16_t> left_groups;
        std::vector<std::uint16_t> right_groups;
        if (!parse_v6_side(left, left_groups) || !parse_v6_side(right, right_groups)) {
            return false;
        }
        if (left_groups.size() + right_groups.size() >= 8) {
            return false;
        }
        groups = left_groups;
        const std::size_t zeros = 8 - left_groups.size() - right_groups.size();
        groups.insert(groups.end(), zeros, 0);
        groups.insert(groups.end(), right_groups.begin(), right_groups.end());
    }

    if (groups.size() != 8) {
        return false;
    }
    for (std::size_t i = 0; i < groups.size(); ++i) {
        out[i * 2] = static_cast<std::uint8_t>(groups[i] >> 8);
        out[i * 2 + 1] = static_cast<std::uint8_t>(groups[i] & 0xff);
    }
    return true;
}

std::string format_group(std::uint16_t group) {
    char buffer[5];
    std::snprintf(buffer, sizeof(buffer), "%x", static_cast<unsigned>(group));
    return std::string(buffer);
}

} // namespace

std::optional<IpAddress> IpAddress::parse(std::string_view text) noexcept {
    try {
        if (text.empty()) {
            return std::nullopt;
        }
        IpAddress address;
        if (text.find(':') != std::string_view::npos) {
            address.is_v6 = true;
            if (!parse_ipv6(text, address.bytes)) {
                return std::nullopt;
            }
        } else {
            address.is_v6 = false;
            std::array<std::uint8_t, 4> v4{};
            if (!parse_ipv4(text, v4)) {
                return std::nullopt;
            }
            for (std::size_t i = 0; i < v4.size(); ++i) {
                address.bytes[i] = v4[i];
            }
        }
        return address;
    } catch (...) {
        return std::nullopt;
    }
}

std::string IpAddress::to_string() const {
    if (!is_v6) {
        char buffer[20];
        std::snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u",
                      static_cast<unsigned>(bytes[0]), static_cast<unsigned>(bytes[1]),
                      static_cast<unsigned>(bytes[2]), static_cast<unsigned>(bytes[3]));
        return std::string(buffer);
    }

    std::array<std::uint16_t, 8> groups{};
    for (std::size_t i = 0; i < groups.size(); ++i) {
        groups[i] = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(bytes[i * 2]) << 8) | bytes[i * 2 + 1]);
    }

    std::size_t best_start = 0;
    std::size_t best_len = 0;
    std::size_t run_start = 0;
    std::size_t run_len = 0;
    for (std::size_t i = 0; i <= groups.size(); ++i) {
        if (i < groups.size() && groups[i] == 0) {
            if (run_len == 0) {
                run_start = i;
            }
            ++run_len;
        } else {
            if (run_len >= 2 && run_len > best_len) {
                best_start = run_start;
                best_len = run_len;
            }
            run_len = 0;
        }
    }

    if (best_len >= 2) {
        std::ostringstream out;
        for (std::size_t i = 0; i < best_start; ++i) {
            if (i != 0) {
                out << ':';
            }
            out << format_group(groups[i]);
        }
        out << "::";
        for (std::size_t i = best_start + best_len; i < groups.size(); ++i) {
            if (i != best_start + best_len) {
                out << ':';
            }
            out << format_group(groups[i]);
        }
        return out.str();
    }

    std::ostringstream out;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        if (i != 0) {
            out << ':';
        }
        out << format_group(groups[i]);
    }
    return out.str();
}

bool IpAddress::operator==(const IpAddress& other) const noexcept {
    if (is_v6 != other.is_v6) {
        return false;
    }
    if (is_v6) {
        return bytes == other.bytes;
    }
    return bytes[0] == other.bytes[0] && bytes[1] == other.bytes[1] &&
           bytes[2] == other.bytes[2] && bytes[3] == other.bytes[3];
}

} // namespace autopath
