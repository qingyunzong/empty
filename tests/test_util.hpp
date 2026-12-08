#ifndef SIXLOWPAN_TEST_UTIL_HPP
#define SIXLOWPAN_TEST_UTIL_HPP

#include "sixlowpan/iphc.hpp"
#include "sixlowpan/types.hpp"

#include <cstdint>

namespace sixlowpan::test {

inline Ipv6Addr makeAddr(std::initializer_list<uint8_t> octets) {
    Ipv6Addr addr;
    std::size_t i = 0;
    for (uint8_t value : octets) {
        addr.b[i++] = value;
    }
    return addr;
}

inline Bytes makePayload(std::initializer_list<uint8_t> octets) {
    return Bytes(octets);
}

inline Bytes makeUdp(uint16_t srcPort, uint16_t dstPort, uint16_t checksum,
                     std::initializer_list<uint8_t> body) {
    Bytes datagram;
    const uint16_t length = static_cast<uint16_t>(8 + body.size());
    datagram.push_back(static_cast<uint8_t>(srcPort >> 8));
    datagram.push_back(static_cast<uint8_t>(srcPort & 0xFF));
    datagram.push_back(static_cast<uint8_t>(dstPort >> 8));
    datagram.push_back(static_cast<uint8_t>(dstPort & 0xFF));
    datagram.push_back(static_cast<uint8_t>(length >> 8));
    datagram.push_back(static_cast<uint8_t>(length & 0xFF));
    datagram.push_back(static_cast<uint8_t>(checksum >> 8));
    datagram.push_back(static_cast<uint8_t>(checksum & 0xFF));
    datagram.insert(datagram.end(), body.begin(), body.end());
    return datagram;
}

inline bool roundTripIphc(const Ipv6Packet& packet, const LinkAddr& srcLink,
                          const LinkAddr& dstLink, const ContextTable& ctx,
                          const IphcEncodeHints& hints, Ipv6Packet& decoded,
                          Bytes& encoded) {
    if (IphcCodec::encode(packet, srcLink, dstLink, ctx, hints, encoded) !=
        Status::Ok) {
        return false;
    }
    std::size_t offset = 0;
    if (IphcCodec::decode(encoded.data(), encoded.size(), offset, srcLink,
                          dstLink, ctx, decoded) != Status::Ok) {
        return false;
    }
    return offset == encoded.size() && decoded == packet;
}

}  // namespace sixlowpan::test

#endif
