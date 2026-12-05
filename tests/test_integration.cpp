#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "srtp/srtp.hpp"
#include "test_framework.hpp"

using namespace srtp;

namespace {

std::vector<uint8_t> asBytes(const std::string& text) {
  return std::vector<uint8_t>(text.data(), text.data() + text.size());
}

template <std::size_t N>
std::array<uint8_t, N> hexArray(const char* text) {
  const std::vector<uint8_t> decoded = hexDecode(text);
  std::array<uint8_t, N> result{};
  for (std::size_t i = 0; i < N && i < decoded.size(); ++i) {
    result[i] = decoded[i];
  }
  return result;
}

KeyRing makeTestRing() {
  KeyRing ring;
  const auto key = hexArray<16>("0102030405060708090a0b0c0d0e0f10");
  const auto salt = hexArray<14>("1112131415161718191a1b1c1d1e");
  ring.addKey({}, key, salt);
  return ring;
}

std::vector<uint8_t> makeRtp(uint16_t sequence, uint32_t ssrc,
                             const std::vector<uint8_t>& payload,
                             uint8_t payloadType = 96) {
  std::vector<uint8_t> packet(12 + payload.size());
  packet[0] = 0x80;  // RTP version 2, no padding/extension/CSRC
  packet[1] = static_cast<uint8_t>(0x80u | (payloadType & 0x7Fu));  // marker
  storeBe16(packet.data() + 2, sequence);
  storeBe32(packet.data() + 4, 0x00000001u);  // timestamp
  storeBe32(packet.data() + 8, ssrc);
  std::copy(payload.begin(), payload.end(), packet.begin() + 12);
  return packet;
}

std::vector<uint8_t> makeRtcp(uint32_t ssrc,
                              const std::vector<uint8_t>& payload,
                              uint8_t packetType = 200) {
  std::vector<uint8_t> packet(8 + payload.size());
  packet[0] = 0x80;
  packet[1] = packetType;
  storeBe16(packet.data() + 2, static_cast<uint16_t>(packet.size() / 4u - 1u));
  storeBe32(packet.data() + 4, ssrc);
  std::copy(payload.begin(), payload.end(), packet.begin() + 8);
  return packet;
}

SrtpConfig defaultConfig(std::size_t replayBits = 128, uint8_t tagLength = 10) {
  SrtpConfig config;
  config.tagLength = tagLength;
  config.replayBits = replayBits;
  return config;
}

}  // namespace

TEST_CASE("Integration ordered 0xFFFF to 0x0000 wrap with correct indices") {
  KeyRing ring = makeTestRing();
  SrtpGateway gateway(ring, defaultConfig());
  const uint32_t ssrc = 0x12345678u;

  const uint16_t sequences[] = {0xFFFE, 0xFFFF, 0x0000, 0x0001};
  const uint64_t expectedIndices[] = {0xFFFEULL, 0xFFFFULL, 65536ULL, 65537ULL};
  for (std::size_t i = 0; i < 4; ++i) {
    const std::vector<uint8_t> plain =
        makeRtp(sequences[i], ssrc, asBytes("wrap-payload-" + std::to_string(i)));
    std::vector<uint8_t> protectedPacket;
    ProtectInfo protectInfo;
    CHECK_STATUS(gateway.protectRtp(ByteView(plain), protectedPacket, nullptr,
                                    &protectInfo),
                 SrtpStatus::Ok);
    CHECK_EQ(protectInfo.index, expectedIndices[i]);

    std::vector<uint8_t> recovered;
    ProtectInfo receiveInfo;
    CHECK_STATUS(gateway.unprotectRtp(ByteView(protectedPacket), recovered,
                                      &receiveInfo),
                 SrtpStatus::Ok);
    CHECK(recovered == plain);
    CHECK_EQ(receiveInfo.index, expectedIndices[i]);
  }
  CHECK_EQ(gateway.rtpRoc(ssrc), uint32_t{1});
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{1});
}

TEST_CASE("Integration out-of-order wrap delivers delayed ROC-1 packet") {
  KeyRing ring = makeTestRing();
  SrtpGateway gateway(ring, defaultConfig());
  const uint32_t ssrc = 0x87654321u;

  // The delayed 0xFFFD packet is captured before the wrap sequence runs.
  const std::vector<uint8_t> delayedPlain =
      makeRtp(0xFFFD, ssrc, asBytes("delayed-old-fffd"));
  std::vector<uint8_t> delayedProtected;
  CHECK_STATUS(gateway.protectRtp(ByteView(delayedPlain), delayedProtected),
               SrtpStatus::Ok);

  const uint16_t forwardSequences[] = {0xFFFE, 0xFFFF, 0x0000,
                                       0x0001, 0x0002, 0x0003};
  std::vector<std::vector<uint8_t>> forwardPackets;
  for (uint16_t sequence : forwardSequences) {
    const std::vector<uint8_t> plain =
        makeRtp(sequence, ssrc, asBytes("forward-" + std::to_string(sequence)));
    std::vector<uint8_t> protectedPacket;
    CHECK_STATUS(gateway.protectRtp(ByteView(plain), protectedPacket),
                 SrtpStatus::Ok);
    forwardPackets.push_back(protectedPacket);
  }

  // Receiver observes the forward wrap first.
  for (std::size_t i = 0; i < forwardPackets.size(); ++i) {
    std::vector<uint8_t> recovered;
    CHECK_STATUS(gateway.unprotectRtp(ByteView(forwardPackets[i]), recovered),
                 SrtpStatus::Ok);
    CHECK(recovered.size() >= 12);
    CHECK_EQ(loadBe16(recovered.data() + 2), forwardSequences[i]);
  }
  CHECK_EQ(gateway.rtpRoc(ssrc), uint32_t{1});
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{3});

  // The late 0xFFFD belongs to ROC 0 and must still decrypt correctly.
  std::vector<uint8_t> recovered;
  CHECK_STATUS(gateway.unprotectRtp(ByteView(delayedProtected), recovered),
               SrtpStatus::Ok);
  CHECK(recovered == delayedPlain);
  CHECK_EQ(gateway.rtpRoc(ssrc), uint32_t{1});
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{3});

  // The same delayed packet is now a replay.
  CHECK_STATUS(gateway.unprotectRtp(ByteView(delayedProtected), recovered),
               SrtpStatus::Replay);
}

TEST_CASE("Integration forged wrap packet does not pollute ROC") {
  KeyRing ring = makeTestRing();
  SrtpGateway gateway(ring, defaultConfig());
  const uint32_t ssrc = 0xABCDEF01u;

  for (uint16_t sequence : {uint16_t{0xFFFE}, uint16_t{0xFFFF}}) {
    const std::vector<uint8_t> plain =
        makeRtp(sequence, ssrc, asBytes("legit"));
    std::vector<uint8_t> protectedPacket;
    CHECK_STATUS(gateway.protectRtp(ByteView(plain), protectedPacket),
                 SrtpStatus::Ok);
    std::vector<uint8_t> recovered;
    CHECK_STATUS(gateway.unprotectRtp(ByteView(protectedPacket), recovered),
                 SrtpStatus::Ok);
    CHECK(recovered == plain);
  }
  CHECK_EQ(gateway.rtpRoc(ssrc), uint32_t{0});
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{0xFFFF});
  const uint64_t topBeforeForgery = gateway.rtpReplayTop(ssrc);
  CHECK_EQ(topBeforeForgery, uint64_t{0xFFFF});

  // A genuine SEQ 0x0000 packet exists; a corrupted copy of it is forged.
  const std::vector<uint8_t> wrapPlain =
      makeRtp(0x0000, ssrc, asBytes("real-wrap-payload"));
  std::vector<uint8_t> wrapProtected;
  CHECK_STATUS(gateway.protectRtp(ByteView(wrapPlain), wrapProtected),
               SrtpStatus::Ok);

  std::vector<uint8_t> tamperedPayload = wrapProtected;
  tamperedPayload[12] = static_cast<uint8_t>(tamperedPayload[12] ^ 0x01u);
  std::vector<uint8_t> recovered;
  CHECK_STATUS(gateway.unprotectRtp(ByteView(tamperedPayload), recovered),
               SrtpStatus::AuthenticationFailed);

  std::vector<uint8_t> tamperedTag = wrapProtected;
  tamperedTag[tamperedTag.size() - 1] =
      static_cast<uint8_t>(tamperedTag[tamperedTag.size() - 1] ^ 0xFFu);
  CHECK_STATUS(gateway.unprotectRtp(ByteView(tamperedTag), recovered),
               SrtpStatus::AuthenticationFailed);

  // State and bitmap top are untouched by the failed authentications.
  CHECK_EQ(gateway.rtpRoc(ssrc), uint32_t{0});
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{0xFFFF});
  CHECK_EQ(gateway.rtpReplayTop(ssrc), topBeforeForgery);

  // The authentic wrap packet still processes and advances ROC exactly once.
  CHECK_STATUS(gateway.unprotectRtp(ByteView(wrapProtected), recovered),
               SrtpStatus::Ok);
  CHECK(recovered == wrapPlain);
  CHECK_EQ(gateway.rtpRoc(ssrc), uint32_t{1});
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{0});

  // Garbage and truncated input are rejected without crashing.
  const std::vector<uint8_t> garbage(48, 0xAB);
  CHECK(gateway.unprotectRtp(ByteView(garbage), recovered) != SrtpStatus::Ok);
  const std::vector<uint8_t> truncated = wrapProtected;
  const std::vector<uint8_t> shortPacket(truncated.begin(),
                                         truncated.begin() + 10);
  CHECK_STATUS(gateway.unprotectRtp(ByteView(shortPacket), recovered),
               SrtpStatus::MalformedPacket);
}

TEST_CASE("Integration MKI dynamic smooth key rotation") {
  KeyRing ring;
  const auto oldKey = hexArray<16>("11111111111111111111111111111111");
  const auto oldSalt = hexArray<14>("2222222222222222222222222222222222");
  const auto newKey = hexArray<16>("33333333333333333333333333333333");
  const auto newSalt = hexArray<14>("4444444444444444444444444444444444");
  const std::vector<uint8_t> oldMki = {0xAA, 0xBB, 0xCC, 0x01};
  const std::vector<uint8_t> newMki = {0xAA, 0xBB, 0xCC, 0x02};

  CHECK_EQ(ring.addKey(oldMki, oldKey, oldSalt), std::size_t{0});
  SrtpGateway gateway(ring, defaultConfig(128, 10));
  const uint32_t ssrc = 0x99887766u;

  // Old-MKI traffic before rotation.
  for (uint16_t sequence = 100; sequence <= 103; ++sequence) {
    const std::vector<uint8_t> plain =
        makeRtp(sequence, ssrc, asBytes("old-key-" + std::to_string(sequence)));
    std::vector<uint8_t> protectedPacket;
    CHECK_STATUS(gateway.protectRtp(ByteView(plain), protectedPacket),
                 SrtpStatus::Ok);
    std::vector<uint8_t> recovered;
    CHECK_STATUS(gateway.unprotectRtp(ByteView(protectedPacket), recovered),
                 SrtpStatus::Ok);
    CHECK(recovered == plain);
  }

  // Capture an old-MKI packet that is delayed across the rotation.
  const std::vector<uint8_t> delayedOldPlain =
      makeRtp(104, ssrc, asBytes("old-key-delayed-104"));
  std::vector<uint8_t> delayedOldProtected;
  CHECK_STATUS(gateway.protectRtp(ByteView(delayedOldPlain),
                                  delayedOldProtected),
               SrtpStatus::Ok);

  // Rotate: provision the new master key and make its MKI active.
  CHECK_EQ(ring.addKey(newMki, newKey, newSalt), std::size_t{1});
  CHECK(ring.setActiveMki(ByteView(newMki)));
  CHECK_EQ(ring.activeIndex(), std::size_t{1});

  std::vector<std::vector<uint8_t>> newPackets;
  for (uint16_t sequence = 105; sequence <= 108; ++sequence) {
    const std::vector<uint8_t> plain =
        makeRtp(sequence, ssrc, asBytes("new-key-" + std::to_string(sequence)));
    std::vector<uint8_t> protectedPacket;
    CHECK_STATUS(gateway.protectRtp(ByteView(plain), protectedPacket),
                 SrtpStatus::Ok);
    CHECK(protectedPacket.size() >= 14);
    const std::size_t mkiOffset = protectedPacket.size() - 10u - 4u;
    CHECK(std::equal(newMki.begin(), newMki.end(),
                     protectedPacket.begin() + static_cast<std::ptrdiff_t>(mkiOffset)));
    newPackets.push_back(protectedPacket);

    std::vector<uint8_t> recovered;
    CHECK_STATUS(gateway.unprotectRtp(ByteView(protectedPacket), recovered),
                 SrtpStatus::Ok);
    CHECK(recovered == plain);
  }
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{108});

  // Smooth rollover: the delayed old-MKI packet still verifies with the
  // retained old key even though the active sender MKI has switched.
  std::vector<uint8_t> recovered;
  CHECK_STATUS(gateway.unprotectRtp(ByteView(delayedOldProtected), recovered),
               SrtpStatus::Ok);
  CHECK(recovered == delayedOldPlain);

  // Replaying a new-MKI packet is rejected by the bitmap.
  CHECK_STATUS(gateway.unprotectRtp(ByteView(newPackets[0]), recovered),
               SrtpStatus::Replay);

  // A packet carrying an unregistered MKI value is rejected and does not
  // advance the verified sequence state.
  const std::vector<uint8_t> unknownPlain =
      makeRtp(109, ssrc, asBytes("unknown-mki-packet"));
  std::vector<uint8_t> unknownProtected;
  CHECK_STATUS(gateway.protectRtp(ByteView(unknownPlain), unknownProtected,
                                  &newMki),
               SrtpStatus::Ok);
  std::vector<uint8_t> badMkiPacket = unknownProtected;
  const std::size_t badMkiOffset = badMkiPacket.size() - 10u - 4u;
  const std::vector<uint8_t> weirdMki = {0x11, 0x22, 0x33, 0x44};
  std::copy(weirdMki.begin(), weirdMki.end(),
            badMkiPacket.begin() + static_cast<std::ptrdiff_t>(badMkiOffset));
  CHECK_STATUS(gateway.unprotectRtp(ByteView(badMkiPacket), recovered),
               SrtpStatus::AuthenticationFailed);
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{108});
}

TEST_CASE("Integration SRTCP index E-bit replay and tamper handling") {
  KeyRing ring = makeTestRing();
  SrtpGateway gateway(ring, defaultConfig(128, 10));
  const uint32_t ssrc = 0x5555AAAAu;

  const std::vector<uint8_t> rtcp1 = makeRtcp(ssrc, asBytes("sr-payload-1"));
  std::vector<uint8_t> packet1;
  CHECK_STATUS(gateway.protectRtcp(ByteView(rtcp1), packet1), SrtpStatus::Ok);
  CHECK_EQ(loadBe32(packet1.data() + packet1.size() - 14u), 0x80000000u);
  std::vector<uint8_t> recovered;
  CHECK_STATUS(gateway.unprotectRtcp(ByteView(packet1), recovered),
               SrtpStatus::Ok);
  CHECK(recovered == rtcp1);

  const std::vector<uint8_t> rtcp2 = makeRtcp(ssrc, asBytes("rr-payload-2"));
  std::vector<uint8_t> packet2;
  CHECK_STATUS(gateway.protectRtcp(ByteView(rtcp2), packet2), SrtpStatus::Ok);
  CHECK_EQ(loadBe32(packet2.data() + packet2.size() - 14u), 0x80000001u);
  CHECK_STATUS(gateway.unprotectRtcp(ByteView(packet2), recovered),
               SrtpStatus::Ok);
  CHECK(recovered == rtcp2);

  // Replay of an already accepted SRTCP packet.
  CHECK_STATUS(gateway.unprotectRtcp(ByteView(packet1), recovered),
               SrtpStatus::Replay);

  // A fresh SRTCP packet whose payload is tampered fails authentication and
  // leaves the SRTCP replay state untouched.
  const std::vector<uint8_t> rtcp3 = makeRtcp(ssrc, asBytes("sdpc-payload-3"));
  std::vector<uint8_t> packet3;
  CHECK_STATUS(gateway.protectRtcp(ByteView(rtcp3), packet3), SrtpStatus::Ok);
  std::vector<uint8_t> tampered = packet3;
  tampered[8] = static_cast<uint8_t>(tampered[8] ^ 0x01u);
  CHECK_STATUS(gateway.unprotectRtcp(ByteView(tampered), recovered),
               SrtpStatus::AuthenticationFailed);
  CHECK_STATUS(gateway.unprotectRtcp(ByteView(packet3), recovered),
               SrtpStatus::Ok);
  CHECK(recovered == rtcp3);

  // E bit clear path: unencrypted RTCP payload, index without E flag.
  SrtpConfig plainRtcpConfig = defaultConfig();
  plainRtcpConfig.encryptRtcp = false;
  SrtpGateway plainGateway(ring, plainRtcpConfig);
  const uint32_t plainSsrc = 0x7777BBBBu;
  const std::vector<uint8_t> rtcpPlain =
      makeRtcp(plainSsrc, asBytes("unencrypted-rtcp"));
  std::vector<uint8_t> plainPacket;
  CHECK_STATUS(plainGateway.protectRtcp(ByteView(rtcpPlain), plainPacket),
               SrtpStatus::Ok);
  CHECK_EQ(loadBe32(plainPacket.data() + plainPacket.size() - 14u), 0x00000000u);
  CHECK(std::equal(rtcpPlain.begin() + 8, rtcpPlain.end(),
                    plainPacket.begin() + 8));
  std::vector<uint8_t> plainRecovered;
  CHECK_STATUS(plainGateway.unprotectRtcp(ByteView(plainPacket), plainRecovered),
               SrtpStatus::Ok);
  CHECK(plainRecovered == rtcpPlain);
}

TEST_CASE("Integration bounded reorder within 128-bit window") {
  KeyRing ring = makeTestRing();
  SrtpGateway gateway(ring, defaultConfig(128));
  const uint32_t ssrc = 0x0F0F0F0Fu;

  std::vector<std::vector<uint8_t>> packets;
  std::vector<std::vector<uint8_t>> plains;
  for (uint16_t sequence = 1; sequence <= 24; ++sequence) {
    const std::vector<uint8_t> plain =
        makeRtp(sequence, ssrc, asBytes("reorder-" + std::to_string(sequence)));
    std::vector<uint8_t> protectedPacket;
    CHECK_STATUS(gateway.protectRtp(ByteView(plain), protectedPacket),
                 SrtpStatus::Ok);
    plains.push_back(plain);
    packets.push_back(protectedPacket);
  }

  // Deterministic permutation that delivers odd/even interleaved.
  std::vector<std::size_t> order = {0, 2, 1, 4, 3, 6, 5, 8, 7, 10, 9, 12,
                                     11, 14, 13, 16, 15, 18, 17, 20, 19, 22,
                                     21, 23};
  for (std::size_t index : order) {
    std::vector<uint8_t> recovered;
    CHECK_STATUS(gateway.unprotectRtp(ByteView(packets[index]), recovered),
                 SrtpStatus::Ok);
    CHECK(recovered == plains[index]);
  }
  CHECK_EQ(gateway.rtpHighestSequence(ssrc), uint16_t{24});

  std::vector<uint8_t> recovered;
  CHECK_STATUS(gateway.unprotectRtp(ByteView(packets[0]), recovered),
               SrtpStatus::Replay);
}

TEST_CASE("Integration 64-bit replay window configuration") {
  KeyRing ring = makeTestRing();
  SrtpGateway gateway(ring, defaultConfig(64));
  const uint32_t ssrc = 0x11223344u;

  const std::vector<uint8_t> plainA = makeRtp(1000, ssrc, asBytes("a"));
  std::vector<uint8_t> packetA;
  CHECK_STATUS(gateway.protectRtp(ByteView(plainA), packetA), SrtpStatus::Ok);
  std::vector<uint8_t> recovered;
  CHECK_STATUS(gateway.unprotectRtp(ByteView(packetA), recovered),
               SrtpStatus::Ok);
  CHECK_STATUS(gateway.unprotectRtp(ByteView(packetA), recovered),
               SrtpStatus::Replay);

  // Moving 70 indices ahead evicts the old index from the 64-bit window.
  const std::vector<uint8_t> plainB = makeRtp(1070, ssrc, asBytes("b"));
  std::vector<uint8_t> packetB;
  CHECK_STATUS(gateway.protectRtp(ByteView(plainB), packetB), SrtpStatus::Ok);
  CHECK_STATUS(gateway.unprotectRtp(ByteView(packetB), recovered),
               SrtpStatus::Ok);
  CHECK_STATUS(gateway.unprotectRtp(ByteView(packetA), recovered),
               SrtpStatus::Replay);
}

TEST_CASE("Integration KDR period triggers automatic session key rotation") {
  KeyRing ring;
  const auto key = hexArray<16>("aabbccddeeff00112233445566778899");
  const auto salt = hexArray<14>("00112233445566778899aabbccdd");
  ring.addKey({}, key, salt, /*keyDerivationRate=*/4);
  SrtpGateway gateway(ring, defaultConfig(128));
  const uint32_t ssrc = 0x22334455u;

  std::vector<std::vector<uint8_t>> packets;
  std::vector<std::vector<uint8_t>> plains;
  for (uint16_t sequence = 0; sequence <= 11; ++sequence) {
    const std::vector<uint8_t> plain =
        makeRtp(sequence, ssrc, asBytes("kdr-" + std::to_string(sequence)));
    std::vector<uint8_t> protectedPacket;
    CHECK_STATUS(gateway.protectRtp(ByteView(plain), protectedPacket),
                 SrtpStatus::Ok);
    plains.push_back(plain);
    packets.push_back(protectedPacket);
  }
  // Sequences 0-3 -> epoch 0, 4-7 -> epoch 1, 8-11 -> epoch 2.
  CHECK_EQ(ring.active().lastEpoch(), uint64_t{2});

  for (std::size_t i = 0; i < packets.size(); ++i) {
    std::vector<uint8_t> recovered;
    CHECK_STATUS(gateway.unprotectRtp(ByteView(packets[i]), recovered),
                 SrtpStatus::Ok);
    CHECK(recovered == plains[i]);
  }
}
