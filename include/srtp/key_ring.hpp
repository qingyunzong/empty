#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "srtp/bytes.hpp"
#include "srtp/kdf.hpp"

namespace srtp {

// Holds the set of master keys available to a gateway and routes inbound
// packets to the correct key via their MKI (Master Key Identifier).
//
// A zero-length MKI marks the default/master key used by packets that do
// not carry an MKI (e.g. the RFC 3711 Appendix B vectors). Multiple
// non-empty MKIs coexist so a rekey can roll over smoothly: the sender
// switches the active MKI while delayed in-flight packets carrying the
// previous MKI keep verifying against the retained entry.
class KeyRing {
public:
  class Entry {
  public:
    Entry(std::vector<uint8_t> mki, MasterKeyMaterial material);

    const std::vector<uint8_t>& mki() const { return mki_; }
    const MasterKeyMaterial& material() const { return material_; }

    // Derives (and caches per epoch) all six session keys for the packet
    // index, applying the entry's key_derivation_rate rotation period.
    DerivedKeyBundle keysForIndex(uint64_t packetIndex) const;

    // Epoch of the most recently served derivation (for rotation tests).
    uint64_t lastEpoch() const { return lastEpoch_; }

  private:
    std::vector<uint8_t> mki_;
    MasterKeyMaterial material_;
    mutable std::unordered_map<uint64_t, DerivedKeyBundle> cache_;
    mutable uint64_t lastEpoch_ = 0;
  };

  KeyRing();

  // Adds a master key. mki may be empty for the default key. Returns the
  // entry index. Duplicate MKI values are rejected (returns npos).
  std::size_t addKey(std::vector<uint8_t> mki,
                     const std::array<uint8_t, kMasterKeySize>& masterKey,
                     const std::array<uint8_t, kMasterSaltSize>& masterSalt,
                     uint64_t keyDerivationRate = 0);

  bool removeMki(ByteView mki);
  void setActive(std::size_t index);
  bool setActiveMki(ByteView mki);

  std::size_t size() const { return entries_.size(); }
  std::size_t activeIndex() const { return active_; }
  const Entry& active() const;
  const Entry* findByMki(ByteView mki) const;

  // Locates the MKI carried immediately before the authentication tag of an
  // inbound packet by suffix-matching registered MKIs. Longest match wins.
  // Returns nullptr when the packet carries no recognizable registered MKI.
  const Entry* matchPacketMki(ByteView packet, std::size_t tagLength) const;

private:
  static constexpr std::size_t kNpos = static_cast<std::size_t>(-1);

  std::vector<Entry> entries_;
  std::size_t active_ = 0;
};

}  // namespace srtp
