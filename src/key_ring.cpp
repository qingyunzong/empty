#include "srtp/key_ring.hpp"

#include <cstddef>
#include <utility>

namespace srtp {

KeyRing::Entry::Entry(std::vector<uint8_t> mki, MasterKeyMaterial material)
    : mki_(std::move(mki)), material_(material) {}

DerivedKeyBundle KeyRing::Entry::keysForIndex(uint64_t packetIndex) const {
  const uint64_t epoch =
      derivationEpoch(packetIndex, material_.keyDerivationRate);
  lastEpoch_ = epoch;
  auto it = cache_.find(epoch);
  if (it != cache_.end()) {
    return it->second;
  }
  DerivedKeyBundle bundle = deriveKeyBundle(material_, epoch);
  cache_.emplace(epoch, bundle);
  return bundle;
}

KeyRing::KeyRing() = default;

std::size_t KeyRing::addKey(std::vector<uint8_t> mki,
                           const std::array<uint8_t, kMasterKeySize>& masterKey,
                           const std::array<uint8_t, kMasterSaltSize>& masterSalt,
                           uint64_t keyDerivationRate) {
  for (const Entry& entry : entries_) {
    if (entry.mki() == mki) {
      return kNpos;
    }
  }
  MasterKeyMaterial material;
  material.masterKey = masterKey;
  material.masterSalt = masterSalt;
  material.keyDerivationRate = keyDerivationRate;
  entries_.emplace_back(std::move(mki), material);
  if (entries_.size() == 1) {
    active_ = 0;
  }
  return entries_.size() - 1;
}

bool KeyRing::removeMki(ByteView mki) {
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    const std::vector<uint8_t>& candidate = entries_[i].mki();
    if (candidate.size() == mki.size() &&
        constantTimeEqual(candidate.data(), mki.data(), mki.size())) {
      entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
      if (active_ >= entries_.size()) {
        active_ = entries_.empty() ? 0 : entries_.size() - 1;
      } else if (active_ > i) {
        --active_;
      }
      return true;
    }
  }
  return false;
}

void KeyRing::setActive(std::size_t index) {
  if (index < entries_.size()) {
    active_ = index;
  }
}

bool KeyRing::setActiveMki(ByteView mki) {
  const Entry* entry = findByMki(mki);
  if (entry == nullptr) {
    return false;
  }
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    if (&entries_[i] == entry) {
      active_ = i;
      return true;
    }
  }
  return false;
}

const KeyRing::Entry& KeyRing::active() const {
  return entries_[active_];
}

const KeyRing::Entry* KeyRing::findByMki(ByteView mki) const {
  for (const Entry& entry : entries_) {
    const std::vector<uint8_t>& candidate = entry.mki();
    if (candidate.size() == mki.size() &&
        constantTimeEqual(candidate.data(), mki.data(), mki.size())) {
      return &entry;
    }
  }
  return nullptr;
}

const KeyRing::Entry* KeyRing::matchPacketMki(ByteView packet,
                                             std::size_t tagLength) const {
  const Entry* best = nullptr;
  std::size_t bestLength = 0;
  for (const Entry& entry : entries_) {
    const std::vector<uint8_t>& mki = entry.mki();
    if (mki.empty()) {
      continue;
    }
    if (packet.size() < tagLength + mki.size()) {
      continue;
    }
    const std::size_t offset = packet.size() - tagLength - mki.size();
    if (constantTimeEqual(packet.data() + offset, mki.data(), mki.size()) &&
        mki.size() > bestLength) {
      best = &entry;
      bestLength = mki.size();
    }
  }
  return best;
}

}  // namespace srtp
