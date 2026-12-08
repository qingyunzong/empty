#ifndef SIXLOWPAN_TYPES_HPP
#define SIXLOWPAN_TYPES_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sixlowpan {

using Bytes = std::vector<uint8_t>;

enum class Status {
    Ok = 0,
    Malformed,
    Unsupported,
    BadContext,
    BadAddressMode,
    Overlap,
    Oversize,
    Incomplete,
    BadLength,
};

const char* statusName(Status status) noexcept;

struct Ipv6Addr {
    std::array<uint8_t, 16> b{};

    static Ipv6Addr fromBytes(const uint8_t data[16]);
    bool isMulticast() const noexcept { return b[0] == 0xFF; }
    bool isUnspecified() const noexcept;
    bool isLinkLocal() const noexcept;
    bool operator==(const Ipv6Addr& other) const noexcept { return b == other.b; }
    bool operator!=(const Ipv6Addr& other) const noexcept { return !(*this == other); }
    std::string toString() const;
    static Ipv6Addr solicitedNode(const Ipv6Addr& unicast);
};

// IEEE 802.15.4 link-layer address: either a 16-bit short address or an EUI-64.
struct LinkAddr {
    uint8_t len = 0;
    std::array<uint8_t, 8> mac{};

    LinkAddr() = default;
    static LinkAddr shortAddr(uint16_t value);
    static LinkAddr eui64(const std::array<uint8_t, 8>& eui);

    bool isShort() const noexcept { return len == 2; }
    bool isEui64() const noexcept { return len == 8; }
    bool empty() const noexcept { return len == 0; }
    bool operator==(const LinkAddr& other) const noexcept;
    bool operator!=(const LinkAddr& other) const noexcept { return !(*this == other); }
};

// 6LoWPAN context table: 16 slots, each holding a /64 prefix (RFC 6282 section 3.2).
struct ContextEntry {
    bool used = false;
    std::array<uint8_t, 8> prefix{};
};

struct ContextTable {
    std::array<ContextEntry, 16> slots{};

    void setContext(uint8_t index, const std::array<uint8_t, 8>& prefix);
    void clearContext(uint8_t index);
    const ContextEntry* findPrefix(const std::array<uint8_t, 8>& prefix) const;
};

// Derive the 64-bit interface identifier from a link-layer address
// (RFC 4944 section 8 / RFC 2464-style EUI-64 rules).
Bytes iidFromLink(const LinkAddr& link);
Ipv6Addr deriveLinkLocal(const LinkAddr& link);

// An IPv6 extension header in its original on-wire form, including the
// leading Next Header and Hdr Ext Len octets.
struct ExtensionHeader {
    uint8_t type = 0;
    Bytes bytes;
    bool operator==(const ExtensionHeader& other) const {
        return type == other.type && bytes == other.bytes;
    }
};

struct Ipv6Packet {
    uint8_t trafficClass = 0;
    uint32_t flowLabel = 0;  // 20 significant bits
    uint8_t nextHeader = 0;
    uint8_t hopLimit = 64;
    Ipv6Addr src;
    Ipv6Addr dst;
    std::vector<ExtensionHeader> extensions;
    Bytes payload;

    bool operator==(const Ipv6Packet& other) const;
};

// Optional overrides for IPHC field selection. Any field left at its default
// (-1 / false) is selected automatically from the packet contents.
struct IphcEncodeHints {
    int tfMode = -1;    // 0..3, see RFC 6282 TF field
    int hlimMode = -1;  // 0..3
    int sac = -1;       // 0 or 1
    int sam = -1;       // 0..3
    int dac = -1;       // 0 or 1
    int dam = -1;       // 0..3
    int sci = -1;       // 0..15
    int dci = -1;       // 0..15
    bool elideUdpChecksum = false;
};

}  // namespace sixlowpan

#endif
