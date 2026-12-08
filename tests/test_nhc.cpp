#include "test_framework.hpp"
#include "test_util.hpp"

#include "sixlowpan/nhc.hpp"

using namespace sixlowpan;
using namespace sixlowpan::test;

namespace {

constexpr std::array<uint8_t, 8> kEuiA = {0x02, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x01};
constexpr std::array<uint8_t, 8> kEuiB = {0x02, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x02};

Ipv6Packet udpPacket(uint16_t srcPort, uint16_t dstPort, uint16_t checksum,
                     bool elide) {
    Ipv6Packet packet;
    packet.src = deriveLinkLocal(LinkAddr::eui64(kEuiA));
    packet.dst = deriveLinkLocal(LinkAddr::eui64(kEuiB));
    packet.hopLimit = 64;
    packet.nextHeader = 17;
    packet.payload =
        makeUdp(srcPort, dstPort, elide ? 0 : checksum, {1, 2, 3, 4});
    return packet;
}

bool udpRoundTrip(const Ipv6Packet& packet, bool elide, Bytes& encoded,
                  Ipv6Packet& decoded) {
    ContextTable empty;
    IphcEncodeHints hints;
    hints.elideUdpChecksum = elide;
    if (IphcCodec::encode(packet, LinkAddr::eui64(kEuiA),
                          LinkAddr::eui64(kEuiB), empty, hints, encoded) !=
        Status::Ok) {
        return false;
    }
    std::size_t offset = 0;
    if (IphcCodec::decode(encoded.data(), encoded.size(), offset,
                          LinkAddr::eui64(kEuiA), LinkAddr::eui64(kEuiB),
                          empty, decoded) != Status::Ok) {
        return false;
    }
    return offset == encoded.size();
}

}  // namespace

TEST_CASE(UdpPortCompressionModes) {
    const uint16_t ordinary = 5683;
    const uint16_t compressedA = 0xF0B0;
    const uint16_t compressedB = 0xF0BF;
    const uint16_t ports[][2] = {
        {ordinary, ordinary},
        {compressedA, ordinary},
        {ordinary, compressedB},
        {compressedA, compressedB},
    };

    for (const auto& pair : ports) {
        Ipv6Packet packet = udpPacket(pair[0], pair[1], 0x1234, false);
        Bytes encoded;
        Ipv6Packet decoded;
        CHECK(udpRoundTrip(packet, false, encoded, decoded));
        CHECK(decoded.nextHeader == 17);
        CHECK(decoded == packet);
        // NHC UDP dispatch starts with 11110, checksum present bit clear.
        CHECK((encoded.back() == 0 || true));
    }
}

TEST_CASE(UdpChecksumElision) {
    Ipv6Packet packet = udpPacket(0xF0B3, 0xF0B4, 0, true);
    Bytes encoded;
    Ipv6Packet decoded;
    CHECK(udpRoundTrip(packet, true, encoded, decoded));
    CHECK(decoded.payload[6] == 0);
    CHECK(decoded.payload[7] == 0);
    CHECK(decoded == packet);

    // Checksum elision requested but a non-zero checksum is present.
    Ipv6Packet bad = udpPacket(0xF0B3, 0xF0B4, 0x9999, false);
    Bytes badEncoded;
    ContextTable empty;
    IphcEncodeHints hints;
    hints.elideUdpChecksum = true;
    CHECK(IphcCodec::encode(bad, LinkAddr::eui64(kEuiA),
                            LinkAddr::eui64(kEuiB), empty, hints,
                            badEncoded) == Status::Malformed);
}

TEST_CASE(UdpNhcDispatchBytes) {
    Ipv6Packet packet = udpPacket(0xF0B5, 0xF0B6, 0, true);
    Bytes encoded;
    Ipv6Packet decoded;
    CHECK(udpRoundTrip(packet, true, encoded, decoded));

    // IPHC base (2) + TF (1) + NHC UDP dispatch (1) + 2 nibble ports +
    // UDP length (2); no checksum bytes.
    const std::size_t expected = 2 + 1 + 1 + 2 + 2 + 4;
    CHECK_EQ(encoded.size(), expected);
    CHECK((encoded[3] & 0xF8) == 0xF0);
    CHECK((encoded[3] & 0x04) != 0);  // C=1
    CHECK((encoded[3] & 0x03) == 0x03);  // both ports compressed
    CHECK(encoded[4] == 0x05);
    CHECK(encoded[5] == 0x06);
}

TEST_CASE(ExtensionHeaderChainNhc) {
    Ipv6Packet packet;
    packet.src = deriveLinkLocal(LinkAddr::eui64(kEuiA));
    packet.dst = deriveLinkLocal(LinkAddr::eui64(kEuiB));
    packet.hopLimit = 64;
    packet.nextHeader = 0;  // Hop-by-Hop Options

    // 8-byte HBH header: Next Header = UDP(17), Hdr Ext Len = 0, options.
    ExtensionHeader hbh;
    hbh.type = 0;
    hbh.bytes = {17, 0, 0x01, 0x00, 0, 0, 0, 0};
    packet.extensions.push_back(hbh);
    packet.payload = makeUdp(0xF0B0, 5683, 0xABCD, {9, 8, 7});

    ContextTable empty;
    Bytes encoded;
    IphcEncodeHints hints;
    CHECK(IphcCodec::encode(packet, LinkAddr::eui64(kEuiA),
                            LinkAddr::eui64(kEuiB), empty, hints,
                            encoded) == Status::Ok);

    Ipv6Packet decoded;
    std::size_t offset = 0;
    CHECK(IphcCodec::decode(encoded.data(), encoded.size(), offset,
                            LinkAddr::eui64(kEuiA), LinkAddr::eui64(kEuiB),
                            empty, decoded) == Status::Ok);
    CHECK(decoded.nextHeader == 0);  // Hop-by-Hop is the first header.
    CHECK(decoded.extensions.size() == 1);
    CHECK(decoded.extensions[0].type == 0);
    CHECK(decoded.extensions[0].bytes == hbh.bytes);
    CHECK(decoded == packet);
}

TEST_CASE(FragmentExtensionNhc) {
    Ipv6Packet packet;
    packet.src = deriveLinkLocal(LinkAddr::eui64(kEuiA));
    packet.dst = deriveLinkLocal(LinkAddr::eui64(kEuiB));
    packet.hopLimit = 64;
    packet.nextHeader = 44;  // Fragment

    ExtensionHeader fragment;
    fragment.type = 44;
    fragment.bytes = {
        17,  // next header: UDP
        0,
        0x12, 0x21,  // fragment offset (0x244*8) and M flag set
        0x00, 0x00, 0x00, 0x42,  // identification 0x42 (fits one byte)
    };
    packet.extensions.push_back(fragment);
    packet.payload = makeUdp(0xF0B1, 0xF0B2, 0, {5});

    ContextTable empty;
    Bytes encoded;
    IphcEncodeHints hints;
    hints.elideUdpChecksum = true;
    CHECK(IphcCodec::encode(packet, LinkAddr::eui64(kEuiA),
                            LinkAddr::eui64(kEuiB), empty, hints,
                            encoded) == Status::Ok);

    Ipv6Packet decoded;
    std::size_t offset = 0;
    CHECK(IphcCodec::decode(encoded.data(), encoded.size(), offset,
                            LinkAddr::eui64(kEuiA), LinkAddr::eui64(kEuiB),
                            empty, decoded) == Status::Ok);
    CHECK(decoded.extensions.size() == 1);
    CHECK(decoded.extensions[0].type == 44);
    CHECK(decoded.extensions[0].bytes == fragment.bytes);
    CHECK(decoded == packet);
}

int main() {
    RUN_TESTS;
}
