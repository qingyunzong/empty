#include "test_framework.hpp"
#include "test_util.hpp"

#include "sixlowpan/fragment.hpp"
#include "sixlowpan/iphc.hpp"

using namespace sixlowpan;
using namespace sixlowpan::test;

namespace {

constexpr std::array<uint8_t, 8> kEuiA = {0x02, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x01};
constexpr std::array<uint8_t, 8> kEuiB = {0x02, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x02};

}  // namespace

TEST_CASE(FullStackUdpRoundTrip) {
    ContextTable contexts;
    contexts.setContext(3, {0x20, 0x01, 0x0d, 0xb8, 0xab, 0xcd, 0, 0});

    Ipv6Packet original;
    original.src.b = {0x20, 0x01, 0x0d, 0xb8, 0xab, 0xcd, 0, 0,
                      0, 0, 0, 0, 0, 0, 0x11, 0x22};
    original.dst.b = {0x20, 0x01, 0x0d, 0xb8, 0xab, 0xcd, 0, 0,
                      0, 0, 0, 0, 0, 0, 0x33, 0x44};
    original.trafficClass = 0x12;
    original.flowLabel = 0x4321;
    original.hopLimit = 255;
    original.nextHeader = 17;
    original.payload = makeUdp(0xF0B7, 0xF0B8, 0x5A5A,
                               {10, 20, 30, 40, 50});

    IphcEncodeHints hints;
    hints.sac = 1;
    hints.sam = 2;
    hints.sci = 3;
    hints.dac = 1;
    hints.dam = 2;
    hints.dci = 3;

    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);

    Bytes compressed;
    CHECK(IphcCodec::encode(original, srcLink, dstLink, contexts, hints,
                            compressed) == Status::Ok);

    Fragmenter fragmenter(FragmentConfig{16, 99});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(compressed, frames) == Status::Ok);
    CHECK(frames.size() >= 2);

    auto clock = std::make_shared<ManualClock>(5000);
    Reassembler reassembler(clock);
    Bytes reassembled;
    Status status = Status::Incomplete;

    // Shuffle: FRAG1 first, then remaining frames in reverse.
    status = reassembler.process(frames[0], srcLink, dstLink, reassembled);
    CHECK(status == Status::Incomplete);
    for (std::size_t i = frames.size() - 1; i >= 1; --i) {
        status = reassembler.process(frames[i], srcLink, dstLink, reassembled);
        if (i == 1) break;
    }
    CHECK(status == Status::Ok);
    CHECK(reassembled == compressed);

    Ipv6Packet decoded;
    std::size_t offset = 0;
    CHECK(IphcCodec::decode(reassembled.data(), reassembled.size(), offset,
                            srcLink, dstLink, contexts, decoded) == Status::Ok);
    CHECK(offset == reassembled.size());
    CHECK(decoded == original);
    CHECK_EQ(decoded.payload[0], 0xF0);
    CHECK_EQ(decoded.payload[1], 0xB7);
}

TEST_CASE(MulticastFullStackRoundTrip) {
    ContextTable empty;
    const LinkAddr srcLink = LinkAddr::shortAddr(0x0001);
    const LinkAddr dstLink = LinkAddr::shortAddr(0x0002);

    Ipv6Packet original;
    original.src = deriveLinkLocal(srcLink);
    original.dst = Ipv6Addr::solicitedNode(
        makeAddr({0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x12, 0x34}));
    original.hopLimit = 64;
    original.nextHeader = 17;
    original.payload = makeUdp(5683, 5684, 0x0000,
                               {1, 1, 1, 1, 1, 1, 1, 1});

    IphcEncodeHints hints;
    hints.elideUdpChecksum = true;
    Bytes compressed;
    CHECK(IphcCodec::encode(original, srcLink, dstLink, empty, hints,
                            compressed) == Status::Ok);

    Fragmenter fragmenter(FragmentConfig{48, 5});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(compressed, frames) == Status::Ok);

    Reassembler reassembler;
    Bytes reassembled;
    for (const Bytes& frame : frames) {
        reassembler.process(frame, srcLink, dstLink, reassembled);
    }

    Ipv6Packet decoded;
    std::size_t offset = 0;
    CHECK(IphcCodec::decode(reassembled.data(), reassembled.size(), offset,
                            srcLink, dstLink, empty, decoded) == Status::Ok);
    CHECK(decoded == original);
}

TEST_CASE(TwelveHundredByteDatagram) {
    ContextTable empty;
    const LinkAddr srcLink = LinkAddr::eui64(kEuiA);
    const LinkAddr dstLink = LinkAddr::eui64(kEuiB);

    Ipv6Packet original;
    original.src = deriveLinkLocal(srcLink);
    original.dst = deriveLinkLocal(dstLink);
    original.hopLimit = 64;
    original.nextHeader = 17;
    original.payload = makeUdp(0xF0B0, 0xF0B0, 0, {});
    original.payload.resize(1280 - 40 + 8);  // large transport payload
    for (std::size_t i = 8; i < original.payload.size(); ++i) {
        original.payload[i] = static_cast<uint8_t>(i & 0xFF);
    }
    original.payload[4] = static_cast<uint8_t>(original.payload.size() >> 8);
    original.payload[5] = static_cast<uint8_t>(original.payload.size() & 0xFF);

    IphcEncodeHints hints;
    hints.elideUdpChecksum = true;
    Bytes compressed;
    CHECK(IphcCodec::encode(original, srcLink, dstLink, empty, hints,
                            compressed) == Status::Ok);
    CHECK(compressed.size() <= 2047);

    Fragmenter fragmenter(FragmentConfig{96, 77});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(compressed, frames) == Status::Ok);

    Reassembler reassembler;
    Bytes reassembled;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        Status status = reassembler.process(frames[i], srcLink, dstLink,
                                            reassembled);
        if (i + 1 == frames.size()) {
            CHECK(status == Status::Ok);
        } else {
            CHECK(status == Status::Incomplete);
        }
    }
    CHECK(reassembled == compressed);

    Ipv6Packet decoded;
    std::size_t offset = 0;
    CHECK(IphcCodec::decode(reassembled.data(), reassembled.size(), offset,
                            srcLink, dstLink, empty, decoded) == Status::Ok);
    CHECK(decoded == original);
}

int main() {
    RUN_TESTS;
}
