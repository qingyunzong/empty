#ifndef SIXLOWPAN_NHC_HPP
#define SIXLOWPAN_NHC_HPP

#include "sixlowpan/types.hpp"

namespace sixlowpan {

// RFC 6282 section 4: LOWPAN_NHC encoding for IPv6 extension headers
// (including the Fragment header) and UDP headers.
struct NhcCodec {
    // Encode the extension header chain plus the transport payload.
    // The last element of the chain must be a UDP header (next header 17);
    // packets whose final header is not UDP are rejected unless the chain
    // ends with an explicit terminator.
    static Status encodeChain(const Ipv6Packet& packet, bool elideUdpChecksum,
                              Bytes& out);

    // Decode an NHC stream starting at data[offset]. On success, offset
    // points past the consumed bytes and the packet is populated.
    static Status decodeChain(const uint8_t* data, std::size_t length,
                              std::size_t& offset, Ipv6Packet& packet);

    // Accessors used by the IPHC codec and tests.
    static uint8_t eidFromNextHeader(uint8_t nextHeader);
    static uint8_t nextHeaderFromEid(uint8_t eid);
};

}  // namespace sixlowpan

#endif
