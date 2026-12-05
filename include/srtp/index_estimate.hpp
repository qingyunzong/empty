#pragma once

#include <cstdint>

namespace srtp {

constexpr uint16_t kSequenceHalfSpace = 32768;  // 2^15
constexpr uint64_t kSequenceModulus = 65536;    // 2^16
constexpr uint64_t kPacketIndexMask = 0x0000FFFFFFFFFFFFULL;  // 48 bits

// Result of the RFC 3711 Appendix A index estimation.
struct IndexEstimate {
  uint32_t rolloverValue;  // v in {ROC-1, ROC, ROC+1} modulo 2^32
  uint64_t packetIndex;    // i = 2^16 * v + SEQ (always within 48 bits)
};

// Exact implementation of the pseudocode in RFC 3711 Appendix A.
//
//   if (s_l < 32768)
//       if (SEQ - s_l > 32768) v = (ROC - 1) mod 2^32
//       else                  v = ROC
//   else
//       if (s_l - 32768 > SEQ) v = (ROC + 1) mod 2^32
//       else                    v = ROC
//   return SEQ + v * 65536
//
// Differences are evaluated with signed 32-bit arithmetic as the RFC notes.
// ROC arithmetic is unsigned modulo 2^32, so ROC == 0 in the ROC-1 branch
// yields v == 0xFFFFFFFF without signed underflow (the explicit guard
// against ROC underflow).
IndexEstimate estimatePacketIndex(uint16_t sequence, uint16_t highestSequence,
                                  uint32_t rolloverCounter);

// Which branch of the update rules (RFC 3711 Section 3.3.1) an estimate
// belongs to.
enum class RocUpdateKind {
  PreviousRoc,  // v == (ROC - 1) mod 2^32: no state update (old packet)
  CurrentRoc,   // v == ROC: s_l = SEQ iff SEQ > s_l
  NextRoc,      // v == (ROC + 1) mod 2^32: ROC = v, s_l = SEQ
};

RocUpdateKind classifyRocUpdate(uint32_t currentRoc, uint32_t estimatedV);

// Applies the authenticated update rules to the local (s_l, ROC) pair.
// Only call this after the authentication tag has been verified.
void applyAuthenticatedUpdate(uint16_t sequence, const IndexEstimate& estimate,
                              uint16_t& highestSequence,
                              uint32_t& rolloverCounter);

// Maintains the verified (s_l, ROC) state for one RTP SSRC. The estimator
// itself is pure; this tracker only stores the committed state.
class RocTracker {
public:
  RocTracker() = default;

  // First observed packet: RFC 3711 initializes s_l to its SEQ; ROC is
  // normally zero unless supplied out-of-band by key management.
  void initialize(uint16_t sequence, uint32_t initialRoc = 0);
  bool initialized() const { return initialized_; }

  IndexEstimate estimate(uint16_t sequence) const;
  void commit(uint16_t sequence, const IndexEstimate& estimate);

  uint16_t highestSequence() const { return highestSequence_; }
  uint32_t rolloverCounter() const { return rolloverCounter_; }
  void setRolloverCounter(uint32_t roc) { rolloverCounter_ = roc; }
  void reset();

private:
  bool initialized_ = false;
  uint16_t highestSequence_ = 0;  // s_l
  uint32_t rolloverCounter_ = 0;  // ROC
};

}  // namespace srtp
