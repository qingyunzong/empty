#include "sixlowpan/types.hpp"

#include <cstdio>
#include <cstring>

namespace sixlowpan {

const char* statusName(Status status) noexcept {
    switch (status) {
        case Status::Ok: return "Ok";
        case Status::Malformed: return "Malformed";
        case Status::Unsupported: return "Unsupported";
        case Status::BadContext: return "BadContext";
        case Status::BadAddressMode: return "BadAddressMode";
        case Status::Overlap: return "Overlap";
        case Status::Oversize: return "Oversize";
        case Status::Incomplete: return "Incomplete";
        case Status::BadLength: return "BadLength";
    }
    return "Unknown";
}

Ipv6Addr Ipv6Addr::fromBytes(const uint8_t data[16]) {
    Ipv6Addr result;
    std::memcpy(result.b.data(), data, 16);
    return result;
}

bool Ipv6Addr::isUnspecified() const noexcept {
    for (uint8_t octet : b) {
        if (octet != 0) {
            return false;
        }
    }
    return true;
}

bool Ipv6Addr::isLinkLocal() const noexcept {
    return b[0] == 0xFE && (b[1] & 0xC0) == 0x80;
}

std::string Ipv6Addr::toString() const {
    char buffer[40];
    std::snprintf(buffer, sizeof(buffer),
                  "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
                  b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                  b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return buffer;
}

Ipv6Addr Ipv6Addr::solicitedNode(const Ipv6Addr& unicast) {
    Ipv6Addr result;
    result.b = {0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0xFF,
                unicast.b[13], unicast.b[14], unicast.b[15]};
    return result;
}

LinkAddr LinkAddr::shortAddr(uint16_t value) {
    LinkAddr result;
    result.len = 2;
    // IEEE 802.15.4 short addresses are carried in little-endian order.
    result.mac[0] = static_cast<uint8_t>(value & 0xFF);
    result.mac[1] = static_cast<uint8_t>(value >> 8);
    return result;
}

LinkAddr LinkAddr::eui64(const std::array<uint8_t, 8>& eui) {
    LinkAddr result;
    result.len = 8;
    result.mac = eui;
    return result;
}

bool LinkAddr::operator==(const LinkAddr& other) const noexcept {
    if (len != other.len) {
        return false;
    }
    for (uint8_t i = 0; i < len; ++i) {
        if (mac[i] != other.mac[i]) {
            return false;
        }
    }
    return true;
}

void ContextTable::setContext(uint8_t index, const std::array<uint8_t, 8>& prefix) {
    slots[index].used = true;
    slots[index].prefix = prefix;
}

void ContextTable::clearContext(uint8_t index) {
    slots[index].used = false;
    slots[index].prefix.fill(0);
}

const ContextEntry* ContextTable::findPrefix(const std::array<uint8_t, 8>& prefix) const {
    for (const ContextEntry& entry : slots) {
        if (entry.used && entry.prefix == prefix) {
            return &entry;
        }
    }
    return nullptr;
}

Bytes iidFromLink(const LinkAddr& link) {
    Bytes iid(8, 0);
    if (link.isShort()) {
        // RFC 4944 section 8: zero-padding + universal/local bit.
        iid = {0x00, 0x00, 0x00, 0xFF, 0xFE, 0x00, link.mac[0], link.mac[1]};
    } else if (link.isEui64()) {
        iid.assign(link.mac.begin(), link.mac.begin() + 8);
        iid[1] = static_cast<uint8_t>(iid[1] ^ 0x02);
    }
    return iid;
}

Ipv6Addr deriveLinkLocal(const LinkAddr& link) {
    Ipv6Addr result;
    result.b[0] = 0xFE;
    result.b[1] = 0x80;
    Bytes iid = iidFromLink(link);
    for (std::size_t i = 0; i < 8; ++i) {
        result.b[8 + i] = iid[i];
    }
    return result;
}

bool Ipv6Packet::operator==(const Ipv6Packet& other) const {
    return trafficClass == other.trafficClass &&
           flowLabel == other.flowLabel &&
           nextHeader == other.nextHeader &&
           hopLimit == other.hopLimit &&
           src == other.src &&
           dst == other.dst &&
           extensions == other.extensions &&
           payload == other.payload;
}

}  // namespace sixlowpan
