#include "srtp/index_estimate.hpp"

namespace srtp {

IndexEstimate estimatePacketIndex(uint16_t sequence, uint16_t highestSequence,
                                  uint32_t rolloverCounter) {
  uint32_t v = rolloverCounter;

  if (highestSequence < kSequenceHalfSpace) {
    // Signed difference of the two 16-bit sequence numbers.
    const int32_t difference =
        static_cast<int32_t>(sequence) - static_cast<int32_t>(highestSequence);
    if (difference > static_cast<int32_t>(kSequenceHalfSpace)) {
      // (ROC - 1) mod 2^32; unsigned wrap is well defined and guards the
      // ROC == 0 underflow case (result is 0xFFFFFFFF).
      v = static_cast<uint32_t>(rolloverCounter - 1u);
    }
  } else {
    const int32_t thresholdDifference =
        static_cast<int32_t>(highestSequence) -
        static_cast<int32_t>(kSequenceHalfSpace);
    if (thresholdDifference > static_cast<int32_t>(sequence)) {
      v = static_cast<uint32_t>(rolloverCounter + 1u);
    }
  }

  const uint64_t packetIndex =
      (static_cast<uint64_t>(v) * kSequenceModulus +
       static_cast<uint64_t>(sequence)) &
      kPacketIndexMask;
  return IndexEstimate{v, packetIndex};
}

RocUpdateKind classifyRocUpdate(uint32_t currentRoc, uint32_t estimatedV) {
  if (estimatedV == static_cast<uint32_t>(currentRoc - 1u)) {
    return RocUpdateKind::PreviousRoc;
  }
  if (estimatedV == currentRoc) {
    return RocUpdateKind::CurrentRoc;
  }
  return RocUpdateKind::NextRoc;
}

void applyAuthenticatedUpdate(uint16_t sequence, const IndexEstimate& estimate,
                              uint16_t& highestSequence,
                              uint32_t& rolloverCounter) {
  switch (classifyRocUpdate(rolloverCounter, estimate.rolloverValue)) {
    case RocUpdateKind::PreviousRoc:
      // Delayed packet from the previous ROC: no state update.
      break;
    case RocUpdateKind::CurrentRoc:
      if (sequence > highestSequence) {
        highestSequence = sequence;
      }
      break;
    case RocUpdateKind::NextRoc:
      rolloverCounter = estimate.rolloverValue;
      highestSequence = sequence;
      break;
  }
}

void RocTracker::initialize(uint16_t sequence, uint32_t initialRoc) {
  initialized_ = true;
  highestSequence_ = sequence;
  rolloverCounter_ = initialRoc;
}

IndexEstimate RocTracker::estimate(uint16_t sequence) const {
  return estimatePacketIndex(sequence, highestSequence_, rolloverCounter_);
}

void RocTracker::commit(uint16_t sequence, const IndexEstimate& estimate) {
  applyAuthenticatedUpdate(sequence, estimate, highestSequence_,
                           rolloverCounter_);
}

void RocTracker::reset() {
  initialized_ = false;
  highestSequence_ = 0;
  rolloverCounter_ = 0;
}

}  // namespace srtp
