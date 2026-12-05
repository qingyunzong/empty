// Minimal end-to-end demonstration of the srtp_gateway library:
//   1. RFC 3711 Appendix B.3 KDF known-answer check,
//   2. 0xFFFF -> 0x0000 wrap with an out-of-order delayed packet,
//   3. forged packet rejection without ROC pollution,
//   4. MKI smooth key rotation.
// Build with the project (CMake target `srtp_demo`); exits non-zero on error.

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "srtp/srtp.hpp"

using namespace srtp;

namespace {

std::array<uint8_t, 16> keyFromHex(const char* text) {
  const std::vector<uint8_t> decoded = hexDecode(text);
  std::array<uint8_t, 16> key{};
  for (std::size_t i = 0; i < key.size() && i < decoded.size(); ++i) {
    key[i] = decoded[i];
  }
  return key;
}

std::array<uint8_t, 14> saltFromHex(const char* text) {
  const std::vector<uint8_t> decoded = hexDecode(text);
  std::array<uint8_t, 14> salt{};
  for (std::size_t i = 0; i < salt.size() && i < decoded.size(); ++i) {
    salt[i] = decoded[i];
  }
  return salt;
}

std::vector<uint8_t> makeRtp(uint16_t sequence, uint32_t ssrc,
                           const std::string& payload) {
  std::vector<uint8_t> packet(12 + payload.size());
  packet[0] = 0x80;
  packet[1] = 0xE0;
  storeBe16(packet.data() + 2, sequence);
  storeBe32(packet.data() + 4, 1);
  storeBe32(packet.data() + 8, ssrc);
  std::memcpy(packet.data() + 12, payload.data(), payload.size());
  return packet;
}

bool check(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "DEMO FAIL: " << message << '\n';
    return false;
  }
  std::cout << "  ok - " << message << '\n';
  return true;
}

}  // namespace

int main() {
  bool ok = true;

  std::cout << "[1] RFC 3711 B.3 KDF vectors\n";
  const auto masterKey = keyFromHex("E1F97A0D3E018BE0D64FA32C06DE4139");
  const auto masterSalt = saltFromHex("0EC675AD498AFEEBB6960B3AABE6");
  MasterKeyMaterial material;
  material.masterKey = masterKey;
  material.masterSalt = masterSalt;
  const DerivedKeyBundle bundle = deriveKeyBundle(material, 0);
  ok &= check(toHex(ByteView(bundle.rtp.encryptionKey)) ==
                  "c61e7a93744f39ee10734afe3ff7a087",
              "label 0x00 session encryption key");
  ok &= check(toHex(ByteView(bundle.rtp.authenticationKey)) ==
                  "cebe321f6ff7716b6fd4ab49af256a156d38baa4",
              "label 0x01 session authentication key");
  ok &= check(toHex(ByteView(bundle.rtp.salt)) ==
                  "30cbbc08863d8c85d49db34a9ae1",
              "label 0x02 session salt");

  KeyRing ring;
  ring.addKey({}, masterKey, masterSalt);
  SrtpConfig config;
  config.tagLength = 10;
  config.replayBits = 128;
  SrtpGateway gateway(ring, config);
  const uint32_t ssrc = 0xCAFEBABE;

  std::cout << "[2] Wrap 0xFFFF -> 0x0000 plus delayed ROC-1 packet\n";
  const std::vector<uint8_t> delayed = makeRtp(0xFFFD, ssrc, "late");
  std::vector<uint8_t> delayedProtected;
  gateway.protectRtp(ByteView(delayed), delayedProtected);

  for (uint16_t seq : {uint16_t{0xFFFE}, uint16_t{0xFFFF}, uint16_t{0x0000},
                       uint16_t{0x0001}, uint16_t{0x0002}, uint16_t{0x0003}}) {
    const std::vector<uint8_t> plain = makeRtp(seq, ssrc, "media");
    std::vector<uint8_t> protectedPacket;
    ok &= check(gateway.protectRtp(ByteView(plain), protectedPacket) ==
                    SrtpStatus::Ok,
                "protect SEQ " + std::to_string(seq));
    std::vector<uint8_t> recovered;
    ok &= check(gateway.unprotectRtp(ByteView(protectedPacket), recovered) ==
                    SrtpStatus::Ok &&
                    recovered == plain,
                "unprotect SEQ " + std::to_string(seq));
  }
  ok &= check(gateway.rtpRoc(ssrc) == 1 &&
                  gateway.rtpHighestSequence(ssrc) == 3,
              "ROC advanced to 1 and s_l = 3");

  std::vector<uint8_t> recovered;
  ok &= check(gateway.unprotectRtp(ByteView(delayedProtected), recovered) ==
                  SrtpStatus::Ok &&
                  recovered == delayed,
              "delayed SEQ 0xFFFD decrypted with estimated ROC-1");
  ok &= check(gateway.unprotectRtp(ByteView(delayedProtected), recovered) ==
                  SrtpStatus::Replay,
              "duplicate delayed packet rejected by replay bitmap");

  std::cout << "[3] Forged packet does not pollute ROC\n";
  SrtpGateway forgeGateway(ring, config);
  const uint32_t forgeSsrc = 0xBEEF0001u;
  for (uint16_t seq : {uint16_t{0xFFFE}, uint16_t{0xFFFF}}) {
    const std::vector<uint8_t> established = makeRtp(seq, forgeSsrc, "prewrap");
    std::vector<uint8_t> establishedProtected;
    forgeGateway.protectRtp(ByteView(established), establishedProtected);
    forgeGateway.unprotectRtp(ByteView(establishedProtected), recovered);
  }
  const uint32_t rocBefore = forgeGateway.rtpRoc(forgeSsrc);
  ok &= check(rocBefore == 0 &&
                  forgeGateway.rtpHighestSequence(forgeSsrc) == 0xFFFF,
              "receiver parked at s_l = 0xFFFF, ROC = 0");

  const std::vector<uint8_t> wrapPlain = makeRtp(0x0000, forgeSsrc, "wrap");
  std::vector<uint8_t> wrapProtected;
  forgeGateway.protectRtp(ByteView(wrapPlain), wrapProtected);
  std::vector<uint8_t> forged = wrapProtected;
  forged[12] = static_cast<uint8_t>(forged[12] ^ 0x01u);
  ok &= check(forgeGateway.unprotectRtp(ByteView(forged), recovered) ==
                  SrtpStatus::AuthenticationFailed,
              "tampered wrap packet fails HMAC");
  ok &= check(forgeGateway.rtpRoc(forgeSsrc) == rocBefore &&
                  forgeGateway.rtpHighestSequence(forgeSsrc) == 0xFFFF,
              "ROC/s_l unchanged after forgery");
  ok &= check(forgeGateway.unprotectRtp(ByteView(wrapProtected), recovered) ==
                  SrtpStatus::Ok && recovered == wrapPlain,
              "genuine wrap packet accepted and ROC advances");
  ok &= check(forgeGateway.rtpRoc(forgeSsrc) == 1, "ROC now 1");

  std::cout << "[4] MKI smooth rotation\n";
  const auto oldKey = keyFromHex("11111111111111111111111111111111");
  const auto oldSalt = saltFromHex("2222222222222222222222222222222222");
  const auto newKey = keyFromHex("33333333333333333333333333333333");
  const auto newSalt = saltFromHex("4444444444444444444444444444444444");
  const std::vector<uint8_t> oldMki = {0xAA, 0xBB, 0xCC, 0x01};
  const std::vector<uint8_t> newMki = {0xAA, 0xBB, 0xCC, 0x02};
  KeyRing rotationRing;
  rotationRing.addKey(oldMki, oldKey, oldSalt);
  SrtpGateway rotationGateway(rotationRing, config);
  const uint32_t rotationSsrc = 0x12340000u;
  const std::vector<uint8_t> oldPacket =
      makeRtp(200, rotationSsrc, "old-mki");
  std::vector<uint8_t> oldProtected;
  rotationGateway.protectRtp(ByteView(oldPacket), oldProtected);
  std::vector<uint8_t> oldRecovered;
  ok &= check(rotationGateway.unprotectRtp(ByteView(oldProtected),
                                          oldRecovered) == SrtpStatus::Ok,
              "old MKI key works before rotation");

  // A second old-MKI packet is captured and delayed across the rekey.
  const std::vector<uint8_t> oldDelayedPlain =
      makeRtp(201, rotationSsrc, "old-mki-delayed");
  std::vector<uint8_t> oldDelayedProtected;
  rotationGateway.protectRtp(ByteView(oldDelayedPlain), oldDelayedProtected);

  rotationRing.addKey(newMki, newKey, newSalt);
  rotationRing.setActiveMki(ByteView(newMki));
  const std::vector<uint8_t> newPacket =
      makeRtp(202, rotationSsrc, "new-mki");
  std::vector<uint8_t> newProtected;
  ok &= check(rotationGateway.protectRtp(ByteView(newPacket), newProtected) ==
                  SrtpStatus::Ok,
              "sender switches to new MKI");
  std::vector<uint8_t> newRecovered;
  ok &= check(rotationGateway.unprotectRtp(ByteView(newProtected),
                                             newRecovered) == SrtpStatus::Ok &&
                  newRecovered == newPacket,
              "new MKI key decrypts");
  ok &= check(rotationGateway.unprotectRtp(ByteView(oldProtected),
                                          oldRecovered) == SrtpStatus::Replay,
              "already accepted old packet is a replay");
  ok &= check(rotationGateway.unprotectRtp(ByteView(oldDelayedProtected),
                                            oldRecovered) == SrtpStatus::Ok &&
                  oldRecovered == oldDelayedPlain,
              "delayed old-MKI packet still decrypts after smooth rotation");

  std::cout << (ok ? "\nSRTP demo completed successfully.\n"
                  : "\nSRTP demo reported failures.\n");
  return ok ? 0 : 1;
}
