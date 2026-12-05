#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace srtp {

// Sliding replay bitmap (RFC 3711 Section 3.3.2 style).
//
// Bit age `d` (0 <= d < Bits) records whether the packet whose index is
// `top - d` has been authenticated. Bit 0 of word 0 is the most recent
// authenticated index (`top`). Indices older than `Bits` positions are
// considered too old and are rejected as replays.
//
// Instantiate with ReplayWindow<64> for a single 64-bit word or
// ReplayWindow<128> for a two-word window.
template <std::size_t Bits>
class ReplayWindow {
  static_assert(Bits == 64 || Bits == 128, "ReplayWindow supports 64 or 128 bits");

  static constexpr std::size_t kWords = Bits / 64;

public:
  ReplayWindow() = default;

  void reset() {
    top_ = 0;
    initialized_ = false;
    bits_.fill(0);
  }

  bool initialized() const { return initialized_; }
  uint64_t top() const { return top_; }
  static constexpr std::size_t capacity() { return Bits; }

  // Returns true if `index` is not an already-seen replay and lies inside
  // (or ahead of) the sliding window. Does not mutate state.
  bool check(uint64_t index) const {
    if (!initialized_) {
      return true;
    }
    if (index > top_) {
      return true;  // genuinely newer than the window top
    }
    const uint64_t age = top_ - index;
    if (age >= Bits) {
      return false;  // outside the window: treat as replay/too old
    }
    const std::size_t word = static_cast<std::size_t>(age / 64u);
    const unsigned bit = static_cast<unsigned>(age % 64u);
    return (bits_[word] & (uint64_t{1} << bit)) == 0;
  }

  // Records an authenticated index. Must be called only after the
  // authentication tag has been verified.
  void add(uint64_t index) {
    if (!initialized_) {
      initialized_ = true;
      top_ = index;
      bits_.fill(0);
      bits_[0] = uint64_t{1};  // age 0
      return;
    }

    if (index > top_) {
      const uint64_t shift = index - top_;
      if (shift >= Bits) {
        bits_.fill(0);
      } else {
        std::array<uint64_t, kWords> shifted{};
        for (std::size_t word = 0; word < kWords; ++word) {
          for (unsigned bit = 0; bit < 64u; ++bit) {
            if ((bits_[word] & (uint64_t{1} << bit)) != 0) {
              const uint64_t age = static_cast<uint64_t>(word * 64u + bit);
              const uint64_t newAge = age + shift;
              if (newAge < Bits) {
                const std::size_t newWord =
                    static_cast<std::size_t>(newAge / 64u);
                const unsigned newBit =
                    static_cast<unsigned>(newAge % 64u);
                shifted[newWord] |= uint64_t{1} << newBit;
              }
            }
          }
        }
        bits_ = shifted;
      }
      top_ = index;
      bits_[0] |= uint64_t{1};  // new top at age 0
      return;
    }

    const uint64_t age = top_ - index;
    if (age < Bits) {
      const std::size_t word = static_cast<std::size_t>(age / 64u);
      const unsigned bit = static_cast<unsigned>(age % 64u);
      bits_[word] |= uint64_t{1} << bit;
    }
  }

  // True if the exact index is currently marked in the bitmap.
  bool marked(uint64_t index) const {
    if (!initialized_ || index > top_) {
      return false;
    }
    const uint64_t age = top_ - index;
    if (age >= Bits) {
      return false;
    }
    const std::size_t word = static_cast<std::size_t>(age / 64u);
    const unsigned bit = static_cast<unsigned>(age % 64u);
    return (bits_[word] & (uint64_t{1} << bit)) != 0;
  }

private:
  uint64_t top_ = 0;
  bool initialized_ = false;
  std::array<uint64_t, kWords> bits_{};
};

}  // namespace srtp
