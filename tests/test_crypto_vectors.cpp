#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "srtp/srtp.hpp"
#include "test_framework.hpp"

using namespace srtp;

namespace {

std::vector<uint8_t> hex(const std::string& text) { return hexDecode(text); }

template <std::size_t N>
std::array<uint8_t, N> toArray(const char* hexText) {
  const std::vector<uint8_t> bytes = hexDecode(hexText);
  if (bytes.size() != N) {
    srtp_test::fail(std::string("bad hex length for ") + hexText);
  }
  std::array<uint8_t, N> result{};
  for (std::size_t i = 0; i < N; ++i) {
    result[i] = bytes[i];
  }
  return result;
}

void expectHex(const std::vector<uint8_t>& actual, const std::string& expected,
               const char* description) {
  const std::vector<uint8_t> wanted = hex(expected);
  if (actual.size() != wanted.size() || actual != wanted) {
    std::string message = std::string(description) + " vector mismatch\n  actual:   " +
                         toHex(ByteView(actual)) + "\n  expected: " + expected;
    srtp_test::fail(message);
  }
}

template <std::size_t N>
std::vector<uint8_t> toVector(const std::array<uint8_t, N>& array) {
  return std::vector<uint8_t>(array.begin(), array.end());
}

KeyRing makeB3Ring(uint64_t kdr = 0) {
  KeyRing ring;
  const std::array<uint8_t, 16> masterKey =
      toArray<16>("E1F97A0D3E018BE0D64FA32C06DE4139");
  const std::array<uint8_t, 14> masterSalt =
      toArray<14>("0EC675AD498AFEEBB6960B3AABE6");
  ring.addKey({}, masterKey, masterSalt, kdr);
  return ring;
}

}  // namespace

TEST_CASE("AES-128 FIPS-197 known answer") {
  const std::array<uint8_t, 16> key =
      toArray<16>("000102030405060708090a0b0c0d0e0f");
  const std::array<uint8_t, 16> plain =
      toArray<16>("00112233445566778899aabbccddeeff");
  uint8_t cipher[16];
  Aes128 aes(key.data());
  aes.encryptBlock(plain.data(), cipher);
  expectHex(std::vector<uint8_t>(cipher, cipher + 16),
            "69c4e0d86a7b0430d8cdb78070b4c55a", "FIPS-197 AES-128 ECB");
}

TEST_CASE("AES-128 independent block vector (OpenSSL cross-check)") {
  const std::array<uint8_t, 16> key =
      toArray<16>("2b7e151628aed2a6abf7158809cf4f3c");
  const std::array<uint8_t, 16> block =
      toArray<16>("f0f1f2f3f4f5f6f7f8f9fafbfcfdff00");
  uint8_t out[16];
  Aes128 aes(key.data());
  aes.encryptBlock(block.data(), out);
  expectHex(std::vector<uint8_t>(out, out + 16),
            "362b7c3c6773516318a077d7fc5073ae", "AES block cross-check");

  uint8_t stream[16];
  aes128CtrKeystream(key.data(), block.data(), stream, sizeof(stream));
  expectHex(std::vector<uint8_t>(stream, stream + 16),
            "362b7c3c6773516318a077d7fc5073ae", "AES-CTR first block");
}

TEST_CASE("SHA-1 standard vectors") {
  uint8_t digest[20];
  Sha1::hash(reinterpret_cast<const uint8_t*>("abc"), 3, digest);
  expectHex(std::vector<uint8_t>(digest, digest + 20),
            "a9993e364706816aba3e25717850c26c9cd0d89d", "SHA1(abc)");
  Sha1::hash(reinterpret_cast<const uint8_t*>(""), 0, digest);
  expectHex(std::vector<uint8_t>(digest, digest + 20),
            "da39a3ee5e6b4b0d3255bfef95601890afd80709", "SHA1(empty)");
}

TEST_CASE("HMAC-SHA1 RFC 2202 vectors") {
  std::array<uint8_t, 20> key0b{};
  key0b.fill(0x0b);
  uint8_t mac[20];
  HmacSha1::compute(key0b.data(), key0b.size(),
                    reinterpret_cast<const uint8_t*>("Hi There"), 8, mac);
  expectHex(std::vector<uint8_t>(mac, mac + 20),
            "b617318655057264e28bc0b6fb378c8ef146be00", "HMAC-SHA1 case 1");

  const uint8_t jefeKey[] = {'J', 'e', 'f', 'e'};
  const char* message = "what do ya want for nothing?";
  HmacSha1::compute(jefeKey, sizeof(jefeKey),
                    reinterpret_cast<const uint8_t*>(message),
                    std::char_traits<char>::length(message), mac);
  expectHex(std::vector<uint8_t>(mac, mac + 20),
            "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79", "HMAC-SHA1 case 2");
}

TEST_CASE("RFC 3711 B.3 KDF RTP labels 0x00/0x01/0x02") {
  const std::array<uint8_t, 16> masterKey =
      toArray<16>("E1F97A0D3E018BE0D64FA32C06DE4139");
  const std::array<uint8_t, 14> masterSalt =
      toArray<14>("0EC675AD498AFEEBB6960B3AABE6");
  MasterKeyMaterial material;
  material.masterKey = masterKey;
  material.masterSalt = masterSalt;

  const SessionKeySet rtp = deriveSessionKeySet(
      material, 0, SrtpLabel::RtpEncryptionKey,
      SrtpLabel::RtpAuthenticationKey, SrtpLabel::RtpSalt);

  expectHex(toVector(rtp.encryptionKey), "c61e7a93744f39ee10734afe3ff7a087",
            "B.3 label 0x00 SRTP encryption key");
  expectHex(toVector(rtp.authenticationKey),
            "cebe321f6ff7716b6fd4ab49af256a156d38baa4",
            "B.3 label 0x01 SRTP authentication key");
  expectHex(toVector(rtp.salt), "30cbbc08863d8c85d49db34a9ae1",
            "B.3 label 0x02 SRTP salt");
}

TEST_CASE("RFC 3711 B.3 PRF walkthrough counter blocks") {
  const std::array<uint8_t, 16> masterKey =
      toArray<16>("E1F97A0D3E018BE0D64FA32C06DE4139");
  const std::array<uint8_t, 14> masterSalt =
      toArray<14>("0EC675AD498AFEEBB6960B3AABE6");

  uint8_t blockOutput[16];
  prfAesCm(masterKey.data(), masterSalt.data(), 0x02, 0, blockOutput, 16);
  // RFC B.3 shows the full AES-CM output block for the salt derivation.
  expectHex(std::vector<uint8_t>(blockOutput, blockOutput + 16),
            "30cbbc08863d8c85d49db34a9ae17ac6",
            "B.3 label 0x02 AES-CM output block");

  uint8_t authOutput[20];
  prfAesCm(masterKey.data(), masterSalt.data(), 0x01, 0, authOutput, 20);
  expectHex(std::vector<uint8_t>(authOutput, authOutput + 20),
            "cebe321f6ff7716b6fd4ab49af256a156d38baa4",
            "B.3 label 0x01 two-block PRF output");

  uint8_t encOutput[16];
  prfAesCm(masterKey.data(), masterSalt.data(), 0x00, 0, encOutput, 16);
  expectHex(std::vector<uint8_t>(encOutput, encOutput + 16),
            "c61e7a93744f39ee10734afe3ff7a087",
            "B.3 label 0x00 PRF output");
}

TEST_CASE("KDF SRTCP labels 0x03/0x04/0x05 are independent") {
  const std::array<uint8_t, 16> masterKey =
      toArray<16>("E1F97A0D3E018BE0D64FA32C06DE4139");
  const std::array<uint8_t, 14> masterSalt =
      toArray<14>("0EC675AD498AFEEBB6960B3AABE6");
  MasterKeyMaterial material;
  material.masterKey = masterKey;
  material.masterSalt = masterSalt;
  const DerivedKeyBundle bundle = deriveKeyBundle(material, 0);

  expectHex(toVector(bundle.rtcp.encryptionKey),
            "4c1aa45a81f73d61c800bbb00fbb1eaa",
            "label 0x03 SRTCP encryption key");
  expectHex(toVector(bundle.rtcp.authenticationKey),
            "8d54534feb49ae8e7993a6bd0b844fc323a93dfd",
            "label 0x04 SRTCP authentication key");
  expectHex(toVector(bundle.rtcp.salt), "9581c7ad87b3e530bf3e4454a8b3",
            "label 0x05 SRTCP salt");

  CHECK(bundle.rtp.encryptionKey != bundle.rtcp.encryptionKey);
  CHECK(bundle.rtp.authenticationKey != bundle.rtcp.authenticationKey);
  CHECK(bundle.rtp.salt != bundle.rtcp.salt);
}

TEST_CASE("KDF key derivation rate epoch mapping and rotation values") {
  CHECK_EQ(derivationEpoch(0, 0), uint64_t{0});
  CHECK_EQ(derivationEpoch(12345, 0), uint64_t{0});
  CHECK_EQ(derivationEpoch(0, 1024), uint64_t{0});
  CHECK_EQ(derivationEpoch(1023, 1024), uint64_t{0});
  CHECK_EQ(derivationEpoch(1024, 1024), uint64_t{1});
  CHECK_EQ(derivationEpoch(2048, 1024), uint64_t{2});

  const std::array<uint8_t, 16> masterKey =
      toArray<16>("E1F97A0D3E018BE0D64FA32C06DE4139");
  const std::array<uint8_t, 14> masterSalt =
      toArray<14>("0EC675AD498AFEEBB6960B3AABE6");
  uint8_t epochOneKey[16];
  prfAesCm(masterKey.data(), masterSalt.data(), 0x00, 1, epochOneKey, 16);
  expectHex(std::vector<uint8_t>(epochOneKey, epochOneKey + 16),
            "53870b4b8e2af0c6f0cc8b1544c34138",
            "KDR epoch 1 label 0x00 key");
}

TEST_CASE("Packet counter block matches RFC IV construction") {
  const std::array<uint8_t, 14> salt =
      toArray<14>("30cbbc08863d8c85d49db34a9ae1");
  uint8_t counter[16];
  buildPacketCounterBlock(salt.data(), 0xCAFEBABEu, 0x1234ULL, counter);
  expectHex(std::vector<uint8_t>(counter, counter + 16),
            "30cbbc084cc3363bd49db34a88d50000", "SRTP packet IV block");
}

TEST_CASE("Golden RFC3711-B3 SRTP RTP packet verifies and decrypts") {
  KeyRing ring = makeB3Ring();
  SrtpConfig config;
  config.tagLength = 10;
  SrtpGateway gateway(ring, config);

  const std::vector<uint8_t> golden = hex(
      "80e0123400000001cafebabee5ff75e44837d5742f0673b5333b81a6"
      "1c78b1b637c4c95ba557");
  const std::vector<uint8_t> plaintext =
      hex("80e0123400000001cafebabe000102030405060708090a0b0c0d0e0f");

  std::vector<uint8_t> recovered;
  ProtectInfo info;
  CHECK_STATUS(gateway.unprotectRtp(ByteView(golden), recovered, &info),
               SrtpStatus::Ok);
  expectHex(recovered,
            "80e0123400000001cafebabe000102030405060708090a0b0c0d0e0f",
            "Golden RTP decryption");
  CHECK_EQ(info.ssrc, uint32_t{0xCAFEBABE});
  CHECK_EQ(info.index, uint64_t{0x1234});
  CHECK(recovered == plaintext);
}

TEST_CASE("Golden RFC3711-B3 SRTP RTP packet with 32-bit tag") {
  KeyRing ring = makeB3Ring();
  SrtpConfig config;
  config.tagLength = 4;
  SrtpGateway gateway(ring, config);

  const std::vector<uint8_t> golden = hex(
      "80e0123400000001cafebabee5ff75e44837d5742f0673b5333b81a61c78b1b6");
  std::vector<uint8_t> recovered;
  CHECK_STATUS(gateway.unprotectRtp(ByteView(golden), recovered),
               SrtpStatus::Ok);
  expectHex(recovered,
            "80e0123400000001cafebabe000102030405060708090a0b0c0d0e0f",
            "Golden RTP tag32 decryption");
}

TEST_CASE("Gateway protect reproduces golden SRTP RTP bytes") {
  KeyRing ring = makeB3Ring();
  SrtpConfig config;
  config.tagLength = 10;
  SrtpGateway gateway(ring, config);

  const std::vector<uint8_t> plaintext =
      hex("80e0123400000001cafebabe000102030405060708090a0b0c0d0e0f");
  const std::vector<uint8_t> expected = hex(
      "80e0123400000001cafebabee5ff75e44837d5742f0673b5333b81a6"
      "1c78b1b637c4c95ba557");
  std::vector<uint8_t> protectedPacket;
  CHECK_STATUS(gateway.protectRtp(ByteView(plaintext), protectedPacket),
               SrtpStatus::Ok);
  expectHex(protectedPacket,
            "80e0123400000001cafebabee5ff75e44837d5742f0673b5333b81a6"
            "1c78b1b637c4c95ba557",
            "Protected RTP matches reference implementation");
  CHECK(protectedPacket == expected);
}

TEST_CASE("Golden SRTCP packet with E bit and 31-bit index verifies") {
  KeyRing ring = makeB3Ring();
  SrtpConfig config;
  config.tagLength = 10;
  SrtpGateway gateway(ring, config);

  const std::vector<uint8_t> golden = hex(
      "80c80004deadbeef54b881d337e1d5da1cd6607910a2"
      "80000004e1728ea103a92ba0606c");
  const std::vector<uint8_t> plaintext =
      hex("80c80004deadbeef525443502d5041594c4f41442121");

  std::vector<uint8_t> recovered;
  ProtectInfo info;
  CHECK_STATUS(gateway.unprotectRtcp(ByteView(golden), recovered, &info),
               SrtpStatus::Ok);
  CHECK(recovered == plaintext);
  CHECK_EQ(info.ssrc, uint32_t{0xDEADBEEF});
  CHECK_EQ(info.index, uint64_t{4});
}

TEST_CASE("Gateway protect reproduces golden SRTCP bytes") {
  KeyRing ring = makeB3Ring();
  SrtpConfig config;
  config.tagLength = 4;
  SrtpGateway gateway(ring, config);
  gateway.setRtcpSenderIndex(0xDEADBEEF, 4);

  const std::vector<uint8_t> plaintext =
      hex("80c80004deadbeef525443502d5041594c4f41442121");
  const std::vector<uint8_t> expected = hex(
      "80c80004deadbeef54b881d337e1d5da1cd6607910a280000004e1728ea1");
  std::vector<uint8_t> protectedPacket;
  CHECK_STATUS(gateway.protectRtcp(ByteView(plaintext), protectedPacket),
               SrtpStatus::Ok);
  CHECK(protectedPacket == expected);
}
