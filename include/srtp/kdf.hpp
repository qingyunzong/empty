#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace srtp {

// RFC 3711 Section 4.3.1 label values selecting the derived key type.
enum class SrtpLabel : uint8_t {
  RtpEncryptionKey = 0x00,
  RtpAuthenticationKey = 0x01,
  RtpSalt = 0x02,
  RtcpEncryptionKey = 0x03,
  RtcpAuthenticationKey = 0x04,
  RtcpSalt = 0x05,
};

constexpr std::size_t kMasterKeySize = 16;   // AES-128 master key
constexpr std::size_t kMasterSaltSize = 14;  // 112-bit master salt
constexpr std::size_t kSessionKeySize = 16;  // AES-128 session encryption key
constexpr std::size_t kAuthKeySize = 20;     // HMAC-SHA1-160 authentication key
constexpr std::size_t kSessionSaltSize = 14; // 112-bit session salt

// Master key material for one MKI. keyDerivationRate (KDR) is the packet
// index period at which session keys are refreshed; zero means the keys are
// derived once at derivation epoch zero and used for the whole session.
struct MasterKeyMaterial {
  std::array<uint8_t, kMasterKeySize> masterKey{};
  std::array<uint8_t, kMasterSaltSize> masterSalt{};
  uint64_t keyDerivationRate = 0;
};

// The three session values used by one direction (SRTP or SRTCP).
struct SessionKeySet {
  std::array<uint8_t, kSessionKeySize> encryptionKey{};
  std::array<uint8_t, kAuthKeySize> authenticationKey{};
  std::array<uint8_t, kSessionSaltSize> salt{};
};

// All six derived session keys (SRTP labels 0x00-0x02, SRTCP labels 0x03-0x05)
// for a single derivation epoch.
struct DerivedKeyBundle {
  uint64_t epoch = 0;
  SessionKeySet rtp;
  SessionKeySet rtcp;
};

// Maps a 48-bit packet index to the KDF derivation index:
//   kdr == 0 -> epoch 0 (RFC 3711 B.3 initial derivation convention)
//   kdr >  0 -> floor(packetIndex / kdr)  (RFC 3711 Section 4.3.1)
uint64_t derivationEpoch(uint64_t packetIndex, uint64_t keyDerivationRate);

// RFC 3711 Section 4.3.3 AES-CM PRF:
//   PRF_n(masterKey, masterSalt, label, derivationIndex)
// The 16-byte AES-CM initial counter block is
//   ( masterSalt XOR right_align(label || derivationIndex[48]) ) || 0x0000
// i.e. the 7-octet label/index string is XORed into the last 7 salt octets
// and two null octets are appended (the "* 2^16" step). Output is the
// leftmost outputLength bytes of AES-128-CTR keystream under masterKey.
void prfAesCm(const uint8_t masterKey[kMasterKeySize],
              const uint8_t masterSalt[kMasterSaltSize], uint8_t label,
              uint64_t derivationIndex, uint8_t* output,
              std::size_t outputLength);

// Derives one session key set for the given direction labels.
SessionKeySet deriveSessionKeySet(const MasterKeyMaterial& material,
                                   uint64_t epoch, SrtpLabel encLabel,
                                   SrtpLabel authLabel, SrtpLabel saltLabel);

// Derives all six session keys for one epoch (auto rotation boundary).
DerivedKeyBundle deriveKeyBundle(const MasterKeyMaterial& material,
                                 uint64_t epoch);

// Builds the 16-byte AES-CM packet counter block for SRTP/SRTCP encryption
// (RFC 3711 Section 4.1.1):
//   counter = ( sessionSalt XOR (0x00000000 || SSRC[32] || index[48]) )
//             || 0x0000
// packetIndex must be less than 2^48. For SRTCP the 31-bit index is passed
// zero-extended.
void buildPacketCounterBlock(const uint8_t sessionSalt[kSessionSaltSize],
                            uint32_t ssrc, uint64_t packetIndex48,
                            uint8_t counter[16]);

}  // namespace srtp
