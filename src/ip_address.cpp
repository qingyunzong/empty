#include "lisp/ip_address.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <sstream>

namespace lisp {

namespace {

bool is_decimal_digit(char c) { return c >= '0' && c <= '9'; }

int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

uint64_t fnv1a64(const uint8_t* data, size_t length) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < length; ++i) {
        hash ^= data[i];
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

std::string format_ipv4(const std::array<uint8_t, 16>& bytes) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u",
                  static_cast<unsigned>(bytes[0]), static_cast<unsigned>(bytes[1]),
                  static_cast<unsigned>(bytes[2]), static_cast<unsigned>(bytes[3]));
    return std::string(buffer);
}

std::string format_ipv6(const std::array<uint8_t, 16>& bytes) {
    uint16_t groups[8];
    for (int i = 0; i < 8; ++i) {
        groups[i] = static_cast<uint16_t>((bytes[2 * i] << 8) | bytes[2 * i + 1]);
    }

    // RFC 5952 style compression of the longest run of zero groups.
    int best_start = -1;
    int best_len = 0;
    int run_start = -1;
    int run_len = 0;
    for (int i = 0; i < 8; ++i) {
        if (groups[i] == 0) {
            if (run_start < 0) run_start = i;
            ++run_len;
            if (run_len > best_len) {
                best_len = run_len;
                best_start = run_start;
            }
        } else {
            run_start = -1;
            run_len = 0;
        }
    }
    if (best_len < 2) {
        best_start = -1;
        best_len = 0;
    }

    std::ostringstream out;
    if (best_start < 0) {
        for (int i = 0; i < 8; ++i) {
            if (i) out << ':';
            out << std::hex << static_cast<unsigned>(groups[i]);
        }
    } else {
        for (int i = 0; i < best_start; ++i) {
            if (i) out << ':';
            out << std::hex << static_cast<unsigned>(groups[i]);
        }
        out << "::";
        for (int i = best_start + best_len; i < 8; ++i) {
            if (i > best_start + best_len) out << ':';
            out << std::hex << static_cast<unsigned>(groups[i]);
        }
    }
    return out.str();
}

// Parses a dotted-quad IPv4 literal into the first four bytes.
bool parse_dotted_quad(const std::string& text, std::array<uint8_t, 16>& out) {
    size_t pos = 0;
    for (int part = 0; part < 4; ++part) {
        if (pos >= text.size() || !is_decimal_digit(text[pos])) return false;
        unsigned value = 0;
        int digits = 0;
        while (pos < text.size() && is_decimal_digit(text[pos])) {
            value = value * 10u + static_cast<unsigned>(text[pos] - '0');
            ++digits;
            ++pos;
            if (digits > 3 || value > 255u) return false;
        }
        if (part < 3) {
            if (pos >= text.size() || text[pos] != '.') return false;
            ++pos;
        }
        out[part] = static_cast<uint8_t>(value);
    }
    return pos == text.size();
}

}  // namespace

std::string IpAddress::to_string() const {
    if (is_ipv4()) return format_ipv4(bytes);
    return format_ipv6(bytes);
}

std::optional<IpAddress> IpAddress::parse_ipv4(const std::string& text) {
    IpAddress addr;
    addr.af = AddressFamily::IPv4;
    if (!parse_dotted_quad(text, addr.bytes)) return std::nullopt;
    return addr;
}

std::optional<IpAddress> IpAddress::parse_ipv6(const std::string& text) {
    if (text.empty()) return std::nullopt;

    // An embedded IPv4 suffix (e.g. ::ffff:10.0.0.1) is converted to two
    // 16-bit groups before the regular hextet expansion.
    std::string expanded = text;
    auto dot = expanded.find('.');
    if (dot != std::string::npos) {
        size_t last_colon = expanded.rfind(':', dot);
        if (last_colon == std::string::npos) return std::nullopt;
        std::string v4 = expanded.substr(last_colon + 1);
        std::array<uint8_t, 16> v4bytes{};
        if (!parse_dotted_quad(v4, v4bytes)) return std::nullopt;
        char replacement[16];
        std::snprintf(replacement, sizeof(replacement), "%x:%x",
                      (v4bytes[0] << 8) | v4bytes[1],
                      (v4bytes[2] << 8) | v4bytes[3]);
        expanded.replace(last_colon + 1, std::string::npos, replacement);
    }

    IpAddress addr;
    addr.af = AddressFamily::IPv6;
    std::array<uint16_t, 8> groups{};
    int group_count = 0;

    size_t double_colon = expanded.find("::");
    std::string head;
    std::string tail;
    if (double_colon != std::string::npos) {
        if (expanded.find("::", double_colon + 2) != std::string::npos) {
            return std::nullopt;  // at most one "::"
        }
        head = expanded.substr(0, double_colon);
        tail = expanded.substr(double_colon + 2);
    } else {
        head = expanded;
    }

    auto parse_groups = [](const std::string& segment, std::array<uint16_t, 8>& out,
                            int& count) -> bool {
        if (segment.empty()) return true;
        size_t pos = 0;
        while (pos < segment.size()) {
            if (count >= 8) return false;
            uint32_t value = 0;
            int digits = 0;
            while (pos < segment.size() && segment[pos] != ':') {
                int digit = hex_value(segment[pos]);
                if (digit < 0) return false;
                value = (value << 4) | static_cast<uint32_t>(digit);
                ++digits;
                ++pos;
                if (digits > 4 || value > 0xFFFFu) return false;
            }
            out[count++] = static_cast<uint16_t>(value);
            if (pos < segment.size()) {
                if (segment[pos] != ':') return false;
                ++pos;
                if (pos == segment.size()) return false;  // trailing ':' without group
            }
        }
        return true;
    };

    std::array<uint16_t, 8> head_groups{};
    std::array<uint16_t, 8> tail_groups{};
    int head_count = 0;
    int tail_count = 0;
    if (!parse_groups(head, head_groups, head_count) ||
        !parse_groups(tail, tail_groups, tail_count)) {
        return std::nullopt;
    }

    if (double_colon == std::string::npos) {
        if (head_count != 8 || tail_count != 0) return std::nullopt;
        groups = head_groups;
        group_count = 8;
    } else {
        int missing = 8 - head_count - tail_count;
        if (missing < 1) return std::nullopt;
        int index = 0;
        for (int i = 0; i < head_count; ++i) groups[index++] = head_groups[i];
        index += missing;
        for (int i = 0; i < tail_count; ++i) groups[index++] = tail_groups[i];
        group_count = index;
        if (group_count != 8) return std::nullopt;
    }

    for (int i = 0; i < 8; ++i) {
        addr.bytes[2 * i] = static_cast<uint8_t>(groups[i] >> 8);
        addr.bytes[2 * i + 1] = static_cast<uint8_t>(groups[i] & 0xFF);
    }
    return addr;
}

std::optional<IpAddress> IpAddress::parse(const std::string& text) {
    if (text.find(':') != std::string::npos) return parse_ipv6(text);
    return parse_ipv4(text);
}

bool IpAddress::operator==(const IpAddress& other) const noexcept {
    return af == other.af && bytes == other.bytes;
}

bool IpAddress::operator<(const IpAddress& other) const noexcept {
    if (af != other.af) return static_cast<uint8_t>(af) < static_cast<uint8_t>(other.af);
    return bytes < other.bytes;
}

IpPrefix IpPrefix::normalized() const {
    IpPrefix result = *this;
    int max_bits = max_length();
    for (int i = length; i < max_bits; ++i) {
        int byte = i >> 3;
        uint8_t mask = static_cast<uint8_t>(0x80u >> (i & 7));
        result.address.bytes[byte] &= static_cast<uint8_t>(~mask);
    }
    return result;
}

bool IpPrefix::is_valid() const noexcept {
    return length <= max_length();
}

bool IpPrefix::contains(const IpAddress& addr) const {
    if (addr.af != address.af || !is_valid()) return false;
    for (uint8_t i = 0; i < length; ++i) {
        if (address_bit(address, i) != address_bit(addr, i)) return false;
    }
    return true;
}

std::string IpPrefix::to_string() const {
    return address.to_string() + "/" + std::to_string(length);
}

std::optional<IpPrefix> IpPrefix::parse(const std::string& text) {
    size_t slash = text.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= text.size()) {
        return std::nullopt;
    }
    std::string addr_text = text.substr(0, slash);
    std::string len_text = text.substr(slash + 1);
    if (len_text.find_first_not_of("0123456789") != std::string::npos) {
        return std::nullopt;
    }
    int length = 0;
    for (char c : len_text) {
        length = length * 10 + (c - '0');
        if (length > 128) return std::nullopt;
    }
    auto addr = IpAddress::parse(addr_text);
    if (!addr) return std::nullopt;
    IpPrefix prefix;
    prefix.address = *addr;
    prefix.length = static_cast<uint8_t>(length);
    if (!prefix.is_valid()) return std::nullopt;
    return prefix.normalized();
}

uint8_t address_bit(const IpAddress& addr, int bit_index) noexcept {
    if (bit_index < 0) return 0;
    int max_bits = addr.is_ipv4() ? 32 : 128;
    if (bit_index >= max_bits) return 0;
    int byte_index = bit_index >> 3;
    int bit_in_byte = 7 - (bit_index & 7);
    return static_cast<uint8_t>((addr.bytes[byte_index] >> bit_in_byte) & 0x1u);
}

uint64_t hash_address(const IpAddress& addr) noexcept {
    uint8_t family = static_cast<uint8_t>(addr.af);
    uint64_t hash = fnv1a64(&family, 1);
    size_t length = addr.is_ipv4() ? 4 : 16;
    hash ^= fnv1a64(addr.bytes.data(), length) + 0x9e3779b97f4a7c15ULL + (hash << 6) +
            (hash >> 2);
    return hash;
}

uint64_t hash_prefix(const IpPrefix& prefix) noexcept {
    uint64_t hash = hash_address(prefix.address);
    hash ^= static_cast<uint64_t>(prefix.length) * 0x9e3779b97f4a7c15ULL;
    return hash;
}

}  // namespace lisp
