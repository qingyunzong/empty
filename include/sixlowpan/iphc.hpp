#ifndef SIXLOWPAN_IPHC_HPP
#define SIXLOWPAN_IPHC_HPP

#include "sixlowpan/types.hpp"

namespace sixlowpan {

// RFC 6282 LOWPAN_IPHC codec. Link-layer addresses are used to derive
// interface identifiers for fully-elided address modes; the context table
// supplies stateful /64 prefixes.
struct IphcCodec {
    static Status encode(const Ipv6Packet& packet, const LinkAddr& srcLink,
                         const LinkAddr& dstLink, const ContextTable& contexts,
                         const IphcEncodeHints& hints, Bytes& out);

    static Status decode(const uint8_t* data, std::size_t length, std::size_t& offset,
                         const LinkAddr& srcLink, const LinkAddr& dstLink,
                         const ContextTable& contexts, Ipv6Packet& packet);
};

}  // namespace sixlowpan

#endif
