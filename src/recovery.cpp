#include "frer/recovery.hpp"

#include <algorithm>
#include <stdexcept>

namespace frer {

const char* toString(RecoveryVerdict verdict) {
    switch (verdict) {
    case RecoveryVerdict::Passed:
        return "passed";
    case RecoveryVerdict::DuplicateDiscarded:
        return "duplicate-discarded";
    case RecoveryVerdict::StaleDiscarded:
        return "stale-discarded";
    case RecoveryVerdict::TaglessDiscarded:
        return "tagless-discarded";
    }
    return "unknown";
}

namespace {

std::vector<uint64_t> makeWords(std::size_t historyLength) {
    return std::vector<uint64_t>((historyLength + 63U) / 64U, 0);
}

} // namespace

// ---------------------------------------------------------------------------
// Vector Recovery Algorithm (IEEE 802.1CB-2017 7.4.3.4 / 7.4.3.6)
// ---------------------------------------------------------------------------

VectorRecovery::VectorRecovery(VectorRecoveryConfig config)
    : config_(std::move(config)), historyWords_(makeWords(config_.historyLength)) {
    if (config_.historyLength == 0 ||
        config_.historyLength > kMaxHistoryLength) {
        throw std::invalid_argument(
            "VectorRecoveryConfig.historyLength out of range [1, 1024]");
    }
    armTimer();
}

void VectorRecovery::armTimer() {
    remainingTicks_ = config_.resetTicks;
}

void VectorRecovery::resetStateToTakeAny() {
    takeAny_ = true;
    // Standard SequenceRecoveryReset initialises RecovSeqNum to the top of
    // the sequence space; the value is irrelevant while TakeAny is true.
    recovSeqNum_ = 0xFFFFU;
    std::fill(historyWords_.begin(), historyWords_.end(), 0ULL);
    armTimer();
}

void VectorRecovery::setHistoryBit(std::size_t index, bool value) {
    const std::size_t word = index / 64U;
    const uint64_t mask = uint64_t(1) << (index % 64U);
    if (value) {
        historyWords_[word] |= mask;
    } else {
        historyWords_[word] &= ~mask;
    }
}

bool VectorRecovery::historyBit(std::size_t index) const {
    if (index >= config_.historyLength) {
        return false;
    }
    return (historyWords_[index / 64U] >> (index % 64U)) & 1ULL;
}

std::vector<uint8_t> VectorRecovery::historySnapshot() const {
    std::vector<uint8_t> snapshot(config_.historyLength, 0);
    for (std::size_t i = 0; i < config_.historyLength; ++i) {
        snapshot[i] = historyBit(i) ? 1U : 0U;
    }
    return snapshot;
}

void VectorRecovery::shiftHistoryOne(int newZeroValue) {
    const std::size_t length = config_.historyLength;

    // ShiftSequenceHistory: the bit leaving index HistoryLength-1 is
    // evicted; an evicted zero denotes a sequence position that was never
    // seen and is counted as a lost packet.
    if (!historyBit(length - 1U)) {
        ++counters_.lostPackets;
    }
    for (std::size_t i = length - 1U; i > 0; --i) {
        setHistoryBit(i, historyBit(i - 1U));
    }
    setHistoryBit(0, newZeroValue != 0);
}

void VectorRecovery::noteDiscard() {
    if (config_.restartTimerOnDiscard && config_.resetTicks != 0) {
        armTimer();
    }
}

RecoveryResult VectorRecovery::process(uint16_t sequence) {
    RecoveryResult result;
    result.sequence = sequence;

    // TakeAny: after INIT/BEGIN/TIMEOUT any sequence re-anchors the
    // instance (standard pseudocode: TakeAny = false; SequenceHistory[0]
    // = 1; RecovSeqNum = sequence_number).
    if (takeAny_) {
        takeAny_ = false;
        std::fill(historyWords_.begin(), historyWords_.end(), 0ULL);
        setHistoryBit(0, true);
        recovSeqNum_ = sequence;
        armTimer();
        ++counters_.passed;
        result.verdict = RecoveryVerdict::Passed;
        result.takeAnyAnchor = true;
        result.delta = 0;
        result.historyIndex = 0;
        return result;
    }

    const int delta = signedSequenceDelta(recovSeqNum_, sequence);
    result.delta = delta;

    if (delta > 0) {
        // Advance the window delta positions exactly like the standard
        // loop: (delta-1) ShiftSequenceHistory(0) for the crossed
        // intermediate sequences, then ShiftSequenceHistory(1) for the
        // received frame itself.
        int zeroShifts = delta - 1;
        while (zeroShifts > 0) {
            shiftHistoryOne(0);
            --zeroShifts;
        }
        shiftHistoryOne(1);

        recovSeqNum_ = sequence;
        armTimer();
        ++counters_.passed;
        result.verdict = RecoveryVerdict::Passed;
        result.historyIndex = 0;
        return result;
    }

    if (delta == 0) {
        // RecovSeqNum itself was marked seen when it was anchored, so
        // bit 0 is set: this is a repeated copy of the current frame.
        if (historyBit(0)) {
            ++counters_.duplicateDiscards;
            noteDiscard();
            result.verdict = RecoveryVerdict::DuplicateDiscarded;
            result.historyIndex = 0;
            return result;
        }
        setHistoryBit(0, true);
        armTimer();
        ++counters_.passed;
        result.verdict = RecoveryVerdict::Passed;
        result.historyIndex = 0;
        return result;
    }

    // delta < 0: the frame is older than RecovSeqNum. Its bitmap position
    // is -delta (bit 0 would be RecovSeqNum itself).
    const int behind = -delta;
    result.historyIndex = static_cast<std::size_t>(behind);

    if (static_cast<std::size_t>(behind) >= config_.historyLength) {
        // Outside the configured acceptance interval: stale frame.
        ++counters_.staleDiscards;
        noteDiscard();
        result.verdict = RecoveryVerdict::StaleDiscarded;
        return result;
    }

    if (historyBit(static_cast<std::size_t>(behind))) {
        ++counters_.duplicateDiscards;
        noteDiscard();
        result.verdict = RecoveryVerdict::DuplicateDiscarded;
        return result;
    }

    // Late arrival of an unseen sequence inside the window: accept it as
    // out-of-order and record the bit.
    setHistoryBit(static_cast<std::size_t>(behind), true);
    armTimer();
    ++counters_.passed;
    ++counters_.outOfOrderPassed;
    result.verdict = RecoveryVerdict::Passed;
    result.outOfOrder = true;
    return result;
}

RecoveryResult VectorRecovery::processTagless() {
    RecoveryResult result;
    result.sequence = 0;
    ++counters_.taglessPackets;
    if (config_.acceptTagless) {
        armTimer();
        ++counters_.passed;
        result.verdict = RecoveryVerdict::Passed;
        return result;
    }
    noteDiscard();
    result.verdict = RecoveryVerdict::TaglessDiscarded;
    return result;
}

bool VectorRecovery::tick() {
    if (config_.resetTicks == 0 || remainingTicks_ == 0) {
        return false;
    }
    --remainingTicks_;
    if (remainingTicks_ != 0) {
        return false;
    }

    // RECOVERY_TIMEOUT -> SequenceRecoveryReset (SetVariablesDueTimeout).
    ++counters_.timeouts;
    resetStateToTakeAny();
    ++counters_.resets;
    return true;
}

void VectorRecovery::advanceTicks(uint32_t ticks) {
    for (uint32_t i = 0; i < ticks; ++i) {
        tick();
    }
}

void VectorRecovery::reset() {
    resetStateToTakeAny();
    ++counters_.resets;
}

// ---------------------------------------------------------------------------
// Match Recovery Algorithm (IEEE 802.1CB-2017 7.4.3.5)
// ---------------------------------------------------------------------------

MatchRecovery::MatchRecovery(MatchRecoveryConfig config)
    : config_(std::move(config)) {
    armTimer();
}

void MatchRecovery::armTimer() {
    remainingTicks_ = config_.resetTicks;
}

void MatchRecovery::resetStateToTakeAny() {
    primed_ = false;
    lastSeq_ = 0xFFFFU;
    armTimer();
}

void MatchRecovery::noteDiscard() {
    if (config_.restartTimerOnDiscard && config_.resetTicks != 0) {
        armTimer();
    }
}

RecoveryResult MatchRecovery::process(uint16_t sequence) {
    RecoveryResult result;
    result.sequence = sequence;

    if (!primed_) {
        primed_ = true;
        lastSeq_ = sequence;
        armTimer();
        ++counters_.passed;
        result.verdict = RecoveryVerdict::Passed;
        result.takeAnyAnchor = true;
        return result;
    }

    if (sequence == lastSeq_) {
        ++counters_.duplicateDiscards;
        noteDiscard();
        result.verdict = RecoveryVerdict::DuplicateDiscarded;
        result.historyIndex = 0;
        return result;
    }

    lastSeq_ = sequence;
    armTimer();
    ++counters_.passed;
    result.verdict = RecoveryVerdict::Passed;
    return result;
}

RecoveryResult MatchRecovery::processTagless() {
    RecoveryResult result;
    ++counters_.taglessPackets;
    if (config_.acceptTagless) {
        armTimer();
        ++counters_.passed;
        result.verdict = RecoveryVerdict::Passed;
        return result;
    }
    noteDiscard();
    result.verdict = RecoveryVerdict::TaglessDiscarded;
    return result;
}

bool MatchRecovery::tick() {
    if (config_.resetTicks == 0 || remainingTicks_ == 0) {
        return false;
    }
    --remainingTicks_;
    if (remainingTicks_ != 0) {
        return false;
    }
    ++counters_.timeouts;
    resetStateToTakeAny();
    ++counters_.resets;
    return true;
}

void MatchRecovery::advanceTicks(uint32_t ticks) {
    for (uint32_t i = 0; i < ticks; ++i) {
        tick();
    }
}

void MatchRecovery::reset() {
    resetStateToTakeAny();
    ++counters_.resets;
}

} // namespace frer
