#include "srtp/kdf.hpp"

#include <cstring>

#include "srtp/aes128.hpp"
#include "srtp/bytes.hpp"

namespace srtp {

uint64_t derivationEpoch(uint64_t packetIndex, uint64_t keyDerivationRate) {
  if (keyDerivationRate == 0) {
    return 0;
  }
  return packetIndex / keyDerivationRate;
}

void prfAesCm(const uint8_t masterKey[kMasterKeySize],
              const uint8_t masterSalt[kMasterSaltSize], uint8_t label,
              uint64_t derivationIndex, uint8_t* output,
              std::size_t outputLength) {
  // x (14 octets) = master salt XOR (label || derivation index as 48-bit BE),
  // with the 7-octet operand right-aligned inside the 14-octet salt.
  uint8_t x[kMasterSaltSize];
  std::memcpy(x, masterSalt, kMasterSaltSize);
  x[7] = static_cast<uint8_t>(x[7] ^ label);
  uint8_t indexBytes[6];
  storeBe48(indexBytes, derivationIndex);
  for (int i = 0; i < 6; ++i) {
    x[8 + i] = static_cast<uint8_t>(x[8 + i] ^ indexBytes[i]);
  }

  // x * 2^16: append two null octets to form the 128-bit AES-CM input block.
  uint8_t counter[16];
  std::memcpy(counter, x, kMasterSaltSize);
  counter[14] = 0x00;
  counter[15] = 0x00;

  aes128CtrKeystream(masterKey, counter, output, outputLength);
}

SessionKeySet deriveSessionKeySet(const MasterKeyMaterial& material,
                                   uint64_t epoch, SrtpLabel encLabel,
                                   SrtpLabel authLabel,
                                   SrtpLabel saltLabel) {
  SessionKeySet keys;
  prfAesCm(material.masterKey.data(), material.masterSalt.data(),
           static_cast<uint8_t>(encLabel), epoch, keys.encryptionKey.data(),
           keys.encryptionKey.size());
  prfAesCm(material.masterKey.data(), material.masterSalt.data(),
           static_cast<uint8_t>(authLabel), epoch,
           keys.authenticationKey.data(), keys.authenticationKey.size());
  prfAesCm(material.masterKey.data(), material.masterSalt.data(),
           static_cast<uint8_t>(saltLabel), epoch, keys.salt.data(),
           keys.salt.size());
  return keys;
}

DerivedKeyBundle deriveKeyBundle(const MasterKeyMaterial& material,
                                 uint64_t epoch) {
  DerivedKeyBundle bundle;
  bundle.epoch = epoch;
  bundle.rtp = deriveSessionKeySet(material, epoch, SrtpLabel::RtpEncryptionKey,
                                   SrtpLabel::RtpAuthenticationKey,
                                   SrtpLabel::RtpSalt);
  bundle.rtcp =
      deriveSessionKeySet(material, epoch, SrtpLabel::RtcpEncryptionKey,
                          SrtpLabel::RtcpAuthenticationKey,
                          SrtpLabel::RtcpSalt);
  return bundle;
}

void buildPacketCounterBlock(const uint8_t sessionSalt[kSessionSaltSize],
                            uint32_t ssrc, uint64_t packetIndex48,
                            uint8_t counter[16]) {
  const uint64_t index = packetIndex48 & 0x0000FFFFFFFFFFFFULL;
  uint8_t operand[14];
  operand[0] = 0x00;
  operand[1] = 0x00;
  operand[2] = 0x00;
  operand[3] = 0x00;
  storeBe32(operand + 4, ssrc);
  storeBe48(operand + 8, index);
  for (std::size_t i = 0; i < kSessionSaltSize; ++i) {
    counter[i] = static_cast<uint8_t>(sessionSalt[i] ^ operand[i]);
  }
  counter[14] = 0x00;
  counter[15] = 0x00;
}

}  // namespace srtp
