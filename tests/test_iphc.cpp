#include "test_framework.hpp"
#include "test_util.hpp"

using namespace sixlowpan;
using namespace sixlowpan::test;

namespace {

constexpr std::array<uint8_t, 8> kEuiA = {0x02, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x01};
constexpr std::array<uint8_t, 8> kEuiB = {0x02, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x02};

ContextTable makeContexts() {
    ContextTable table;
    table.setContext(2, {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0x00, 0x00});
    table.setContext(9, {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x02, 0x00, 0x00});
    return table;
}

Ipv6Packet basePacket(const Ipv6Addr& src, const Ipv6Addr& dst) {
    Ipv6Packet packet;
    packet.src = src;
    packet.dst = dst;
    packet.hopLimit = 64;
    packet.nextHeader = 59;
    packet.payload = makePayload({0xDE, 0xAD, 0xBE, 0xEF});
    return packet;
}

}  // namespace

TEST_CASE(StatelessUnicastAllModes) {
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);
    ContextTable empty;

    const Ipv6Addr global =
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
    const Ipv6Addr llDerived = deriveLinkLocal(srcLink);
    const Ipv6Addr llIid64 =
        makeAddr({0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0xAA, 0xBB, 0xCC, 0xDD,
                  0xEE, 0xFF, 0x11, 0x22});
    const Ipv6Addr llIid16 =
        makeAddr({0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x34, 0x56});

    const Ipv6Addr sources[] = {global, llDerived, llIid64, llIid16};
    const Ipv6Addr destinations[] = {
        global,
        deriveLinkLocal(dstLink),
        makeAddr({0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0x11, 0x22, 0x33, 0x44,
                  0x55, 0x66, 0x77, 0x88}),
        makeAddr({0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x99, 0xAA}),
    };

    for (const Ipv6Addr& src : sources) {
        for (const Ipv6Addr& dst : destinations) {
            Ipv6Packet packet = basePacket(src, dst);
            Ipv6Packet decoded;
            Bytes encoded;
            IphcEncodeHints hints;
            CHECK(roundTripIphc(packet, srcLink, dstLink, empty, hints,
                                decoded, encoded));
        }
    }

    Ipv6Packet forced = basePacket(llDerived, deriveLinkLocal(dstLink));
    IphcEncodeHints forcedHints;
    forcedHints.sam = 0;
    Ipv6Packet decoded;
    Bytes encoded;
    CHECK(roundTripIphc(forced, srcLink, dstLink, empty, forcedHints, decoded,
                        encoded));

    Ipv6Packet mismatched = basePacket(llIid64, deriveLinkLocal(dstLink));
    IphcEncodeHints badHint;
    badHint.sam = 3;
    Bytes badEncoded;
    CHECK(IphcCodec::encode(mismatched, srcLink, dstLink, empty, badHint,
                            badEncoded) == Status::BadAddressMode);
}

TEST_CASE(ShortAddressIidModes) {
    const LinkAddr srcLink = LinkAddr::shortAddr(0x1234);
    const LinkAddr dstLink = LinkAddr::shortAddr(0xABCD);
    ContextTable empty;

    const Ipv6Addr src = deriveLinkLocal(srcLink);
    const Ipv6Addr dst = deriveLinkLocal(dstLink);
    Ipv6Packet packet = basePacket(src, dst);

    Ipv6Packet decoded;
    Bytes encoded;
    IphcEncodeHints hints;
    CHECK(roundTripIphc(packet, srcLink, dstLink, empty, hints, decoded,
                        encoded));
    CHECK(decoded.src == src);
    CHECK(decoded.dst == dst);

    // RFC 4944 short-address IID: 0000:00ff:fe00:1234. The 16-bit short
    // address occupies the trailing two IID octets in little-endian order.
    CHECK(src.b[8] == 0x00);
    CHECK(src.b[9] == 0x00);
    CHECK(src.b[10] == 0x00);
    CHECK(src.b[11] == 0xFF);
    CHECK(src.b[12] == 0xFE);
    CHECK(src.b[13] == 0x00);
    CHECK(src.b[14] == 0x34);
    CHECK(src.b[15] == 0x12);
}

TEST_CASE(StatefulContextModes) {
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);
    ContextTable table = makeContexts();

    const Ipv6Addr srcIid =
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0, 0, 0xAA, 0xBB,
                  0xCC, 0xDD, 0xEE, 0xFF, 0x11, 0x22});
    const Ipv6Addr srcShort =
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0, 0, 0, 0, 0, 0,
                  0, 0, 0x77, 0x88});
    Ipv6Addr srcDerived;
    srcDerived.b = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0, 0, 0, 0, 0, 0,
                    0, 0, 0, 0};
    {
        Bytes iid = iidFromLink(srcLink);
        for (std::size_t i = 0; i < 8; ++i) srcDerived.b[8 + i] = iid[i];
    }

    const Ipv6Addr destinations[] = {
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0x00, 0x02, 0, 0, 0x11, 0x22,
                  0x33, 0x44, 0x55, 0x66, 0x77, 0x88}),
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0x00, 0x02, 0, 0, 0, 0, 0, 0,
                  0, 0, 0x44, 0x55}),
        [&] {
            Ipv6Addr addr;
            addr.b = {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x02, 0, 0,
                      0, 0, 0, 0, 0, 0, 0, 0};
            Bytes iid = iidFromLink(dstLink);
            for (std::size_t i = 0; i < 8; ++i) addr.b[8 + i] = iid[i];
            return addr;
        }(),
    };
    const Ipv6Addr sources[] = {srcIid, srcShort, srcDerived};

    for (int s = 0; s < 3; ++s) {
        for (int d = 0; d < 3; ++d) {
            Ipv6Packet packet = basePacket(sources[s], destinations[d]);
            IphcEncodeHints hints;
            hints.sac = 1;
            hints.sam = s + 1;
            hints.sci = 2;
            hints.dac = 1;
            hints.dam = d + 1;
            hints.dci = 9;

            Ipv6Packet decoded;
            Bytes encoded;
            CHECK(roundTripIphc(packet, srcLink, dstLink, table, hints,
                                decoded, encoded));
            CHECK((encoded[1] & 0x80) != 0);
            CHECK(encoded[2] == 0x29);
        }
    }

    Ipv6Packet packet = basePacket(srcIid, destinations[0]);
    IphcEncodeHints hints;
    hints.sac = 1;
    hints.sci = 14;
    hints.sam = 1;
    Bytes encoded;
    CHECK(IphcCodec::encode(packet, srcLink, dstLink, table, hints, encoded) ==
          Status::BadContext);
}

TEST_CASE(ContextSwitchReusesSlots) {
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);
    ContextTable table = makeContexts();

    const Ipv6Addr prefix2 =
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01, 0, 0, 0, 0, 0, 0,
                  0, 0, 0x01, 0x02});
    const Ipv6Addr prefix9 =
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0x00, 0x02, 0, 0, 0, 0, 0, 0,
                  0, 0, 0x03, 0x04});

    Ipv6Packet packet = basePacket(prefix2, prefix9);
    IphcEncodeHints hints;
    hints.sac = 1;
    hints.sam = 2;
    hints.sci = 2;
    hints.dac = 1;
    hints.dam = 2;
    hints.dci = 9;
    Ipv6Packet decoded;
    Bytes encoded;
    CHECK(roundTripIphc(packet, srcLink, dstLink, table, hints, decoded,
                        encoded));

    // Replace the prefix in slot 2; the same context slot now decodes to
    // the new prefix.
    table.setContext(2, {0x20, 0x01, 0x0d, 0xb8, 0x00, 0x03, 0, 0});
    const Ipv6Addr switched =
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0x00, 0x03, 0, 0, 0, 0, 0, 0,
                  0, 0, 0x05, 0x06});
    Ipv6Packet switchedPacket = basePacket(switched, prefix9);
    Ipv6Packet switchedDecoded;
    Bytes switchedEncoded;
    CHECK(roundTripIphc(switchedPacket, srcLink, dstLink, table, hints,
                        switchedDecoded, switchedEncoded));
    CHECK(switchedDecoded.src.b[5] == 0x03);
}

TEST_CASE(StatelessMulticastAllModes) {
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);
    ContextTable empty;

    const Ipv6Addr src = deriveLinkLocal(srcLink);
    const Ipv6Addr fullMcast =
        makeAddr({0xFF, 0x05, 0x40, 0x30, 0, 0, 0, 0, 0, 0, 0, 0,
                  0x12, 0x34, 0x56, 0x78});
    const Ipv6Addr solicited = Ipv6Addr::solicitedNode(
        makeAddr({0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0,
                  0, 0xAB, 0xCD, 0xEF}));
    const Ipv6Addr mcast32 =
        makeAddr({0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                  0, 0xAA, 0xBB, 0xCC});
    const Ipv6Addr mcast8 =
        makeAddr({0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x77});

    const Ipv6Addr groups[] = {fullMcast, solicited, mcast32, mcast8};
    for (const Ipv6Addr& group : groups) {
        Ipv6Packet packet = basePacket(src, group);
        Ipv6Packet decoded;
        Bytes encoded;
        IphcEncodeHints hints;
        CHECK(roundTripIphc(packet, srcLink, dstLink, empty, hints, decoded,
                            encoded));
        CHECK((encoded[1] & 0x08) != 0);  // M bit set
    }

    // Explicit DAM values and their inline sizes.
    struct Case {
        Ipv6Addr addr;
        int dam;
        std::size_t inlineSize;
    };
    const Case cases[] = {
        {fullMcast, 0, 16},
        {solicited, 1, 6},
        {mcast32, 2, 5},
        {mcast8, 3, 1},
    };
    for (const Case& testCase : cases) {
        Ipv6Packet packet = basePacket(src, testCase.addr);
        IphcEncodeHints hints;
        hints.dam = testCase.dam;
        Bytes encoded;
        CHECK(IphcCodec::encode(packet, srcLink, dstLink, empty, hints,
                                encoded) == Status::Ok);
        const std::size_t headerSize =
            2 + 1 /* TF */ + 1 /* NHC no-next-header */ + testCase.inlineSize;
        CHECK(encoded.size() == headerSize + packet.payload.size());
        Ipv6Packet decoded;
        std::size_t offset = 0;
        CHECK(IphcCodec::decode(encoded.data(), encoded.size(), offset,
                                srcLink, dstLink, empty, decoded) == Status::Ok);
        CHECK(decoded.dst == testCase.addr);
    }
}

TEST_CASE(StatefulMulticastRfc3306) {
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);
    ContextTable table = makeContexts();

    const Ipv6Addr src = deriveLinkLocal(srcLink);
    // ff3x: unicast-prefix-based multicast; prefix matches context slot 2.
    const Ipv6Addr group =
        makeAddr({0xFF, 0x35, 0, 0, 0x77, 0x20, 0x01, 0x0d, 0xb8, 0x00, 0x01,
                  0x00, 0x00, 0x00, 0x00, 0x42});
    Ipv6Packet packet = basePacket(src, group);

    IphcEncodeHints hints;
    hints.dac = 1;
    hints.dam = 0;
    hints.dci = 2;
    Bytes encoded;
    CHECK(IphcCodec::encode(packet, srcLink, dstLink, table, hints, encoded) ==
          Status::Ok);

    Ipv6Packet decoded;
    std::size_t offset = 0;
    CHECK(IphcCodec::decode(encoded.data(), encoded.size(), offset, srcLink,
                            dstLink, table, decoded) == Status::Ok);
    CHECK(decoded.dst == group);
    CHECK(decoded.src == src);
}

TEST_CASE(TfAndHopLimitModes) {
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);
    ContextTable empty;
    const Ipv6Addr src = deriveLinkLocal(srcLink);
    const Ipv6Addr dst = deriveLinkLocal(dstLink);

    const struct {
        uint8_t trafficClass;
        uint32_t flowLabel;
        uint8_t hopLimit;
        int tfMode;
    } cases[] = {
        {0x00, 0x00000, 64, 3},
        {0x2A, 0x00000, 1, 2},
        {0x01, 0x12345, 255, 1},
        {0x2B, 0xABCDE, 100, 0},
    };

    for (const auto& testCase : cases) {
        Ipv6Packet packet = basePacket(src, dst);
        packet.trafficClass = testCase.trafficClass;
        packet.flowLabel = testCase.flowLabel;
        packet.hopLimit = testCase.hopLimit;

        IphcEncodeHints hints;
        hints.tfMode = testCase.tfMode;
        Ipv6Packet decoded;
        Bytes encoded;
        CHECK(roundTripIphc(packet, srcLink, dstLink, empty, hints, decoded,
                            encoded));
        CHECK_EQ(decoded.trafficClass, testCase.trafficClass);
        CHECK_EQ(decoded.flowLabel, testCase.flowLabel);
        CHECK_EQ(decoded.hopLimit, testCase.hopLimit);
    }

    // Invalid forced TF mode must be rejected.
    Ipv6Packet packet = basePacket(src, dst);
    IphcEncodeHints hints;
    hints.tfMode = 0;
    packet.flowLabel = 1;
    hints.tfMode = 3;
    Bytes encoded;
    CHECK(IphcCodec::encode(packet, srcLink, dstLink, empty, hints, encoded) ==
          Status::Malformed);
}

TEST_CASE(UnspecifiedSourceAndEui64Flip) {
    ContextTable empty;
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);

    // Unspecified source (::) encodes with SAC=0/SAM=0 and no inline bytes.
    Ipv6Packet packet = basePacket(Ipv6Addr{}, deriveLinkLocal(dstLink));
    Ipv6Packet decoded;
    Bytes encoded;
    IphcEncodeHints hints;
    CHECK(roundTripIphc(packet, srcLink, dstLink, empty, hints, decoded,
                        encoded));
    CHECK(decoded.src.isUnspecified());

    // EUI-64 IID derivation flips the universal/local bit (b[1] ^= 0x02).
    const Ipv6Addr derived = deriveLinkLocal(srcLink);
    CHECK(derived.b[8] == kEuiA[0]);
    CHECK(derived.b[9] == (kEuiA[1] ^ 0x02));  // U/L bit toggled
    CHECK(derived.b[15] == kEuiA[7]);

    // Stateless SAM=00 forces the full 128-bit source inline.
    Ipv6Packet globalPacket =
        basePacket(makeAddr({0x20, 0x01, 0x0d, 0xb8, 1, 2, 3, 4, 5, 6, 7,
                             8, 9, 10, 11, 12}),
                   deriveLinkLocal(dstLink));
    IphcEncodeHints fullHint;
    fullHint.sam = 0;
    Ipv6Packet fullDecoded;
    Bytes fullEncoded;
    CHECK(roundTripIphc(globalPacket, srcLink, dstLink, empty, fullHint,
                        fullDecoded, fullEncoded));
}

int main() {
    RUN_TESTS;
}
