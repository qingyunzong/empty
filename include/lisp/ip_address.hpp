// SPDX-License-Identifier: MIT
//
// Minimal IPv4/IPv6 address and prefix types used by the LISP control
// plane library.  Only the C++17 standard library is required.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace lisp {

enum class AddressFamily : uint8_t {
    IPv4 = 4,
    IPv6 = 6,
};

// Network-order address bytes.  For IPv4 the address occupies bytes [0,4);
// for IPv6 it occupies all 16 bytes.  The remaining bytes are zero.
struct IpAddress {
    AddressFamily af = AddressFamily::IPv4;
    std::array<uint8_t, 16> bytes{};

    bool is_ipv4() const noexcept { return af == AddressFamily::IPv4; }
    bool is_ipv6() const noexcept { return af == AddressFamily::IPv6; }

    std::string to_string() const;

    static std::optional<IpAddress> parse(const std::string& text);
    static std::optional<IpAddress> parse_ipv4(const std::string& text);
    static std::optional<IpAddress> parse_ipv6(const std::string& text);

    bool operator==(const IpAddress& other) const noexcept;
    bool operator!=(const IpAddress& other) const noexcept { return !(*this == other); }
    bool operator<(const IpAddress& other) const noexcept;
};

struct IpPrefix {
    IpAddress address;
    uint8_t length = 0;

    AddressFamily family() const noexcept { return address.af; }
    uint8_t max_length() const noexcept {
        return address.is_ipv4() ? 32 : 128;
    }

    // Returns the prefix with all host bits cleared.
    IpPrefix normalized() const;

    bool contains(const IpAddress& addr) const;
    bool is_valid() const noexcept;

    std::string to_string() const;

    static std::optional<IpPrefix> parse(const std::string& text);

    bool operator==(const IpPrefix& other) const noexcept {
        return length == other.length && address == other.address;
    }
    bool operator!=(const IpPrefix& other) const noexcept { return !(*this == other); }
};

// Bit i (0 = most significant bit of the network-order address) of an address.
uint8_t address_bit(const IpAddress& addr, int bit_index) noexcept;

// Stable 64-bit hash of an address/prefix, suitable for unordered containers.
uint64_t hash_address(const IpAddress& addr) noexcept;
uint64_t hash_prefix(const IpPrefix& prefix) noexcept;

struct IpAddressHash {
    size_t operator()(const IpAddress& addr) const noexcept {
        return static_cast<size_t>(hash_address(addr));
    }
};

struct IpPrefixHash {
    size_t operator()(const IpPrefix& prefix) const noexcept {
        return static_cast<size_t>(hash_prefix(prefix));
    }
};

}  // namespace lisp
