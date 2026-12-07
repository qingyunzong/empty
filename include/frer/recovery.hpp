#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "frer/rtag.hpp"

namespace frer {

/// Decision of a sequence recovery function for one received frame.
enum class RecoveryVerdict : uint8_t {
    /// Accepted and delivered to the next forwarding stage.
    Passed = 0,
    /// Rejected because the sequence was already seen (duplicate replica).
    DuplicateDiscarded,
    /// Rejected because the sequence is older than the history window.
    StaleDiscarded,
    /// Rejected because the frame carries no R-TAG and tagless pass is off.
    TaglessDiscarded,
};

/// Stable short name for traces/logs.
const char* toString(RecoveryVerdict verdict);

/// Cumulative counters of a recovery instance, mirroring the
/// frerCpsSeqRcvy* managed counters of IEEE 802.1CB-2017 clause 10.8.
/// Counters are cumulative across SequenceRecoveryReset calls (a reset
/// only re-initialises algorithm state, not statistics).
struct RecoveryCounters {
    uint64_t passed = 0;              ///< frerCpsSeqRcvyPassedPackets
    uint64_t duplicateDiscards = 0;   ///< Frames eliminated as duplicates
    uint64_t staleDiscards = 0;       ///< Frames outside the vector window
    uint64_t outOfOrderPassed = 0;    ///< Accepted from behind RecovSeqNum
    uint64_t taglessPackets = 0;      ///< frerCpsSeqRcvyTaglessPackets
    uint64_t lostPackets = 0;         ///< frerCpsSeqRcvyLostPackets
    uint64_t resets = 0;              ///< frerCpsSeqRcvyResets
    uint64_t timeouts = 0;            ///< RECOVERY_TIMEOUT events

    /// Total frames rejected by the recovery function (the "discarded"
    /// counter consumed by the latent error detector).
    uint64_t discardedPackets() const {
        return duplicateDiscards + staleDiscards + taglessPackets;
    }
};

/// Detailed result of processing one frame.
struct RecoveryResult {
    RecoveryVerdict verdict = RecoveryVerdict::StaleDiscarded;
    uint16_t sequence = 0;
    /// Signed modulo-2^16 delta against RecovSeqNum; 0 for a TakeAny
    /// anchor (the anchor bypasses delta comparison).
    int delta = 0;
    /// Bitmap index inspected or set (0 == RecovSeqNum).
    std::size_t historyIndex = 0;
    /// True when the frame re-anchored the instance from TakeAny state.
    bool takeAnyAnchor = false;
    /// True when an older sequence inside the window was accepted late.
    bool outOfOrder = false;

    bool passed() const { return verdict == RecoveryVerdict::Passed; }
    const char* verdictName() const { return toString(verdict); }
};

/// Configuration of the Vector Recovery Algorithm (7.4.3.4).
struct VectorRecoveryConfig {
    /// frerSeqRcvyHistoryLength: number of bits in the sliding
    /// SequenceHistory bitmap. Bit i tracks sequence (RecovSeqNum - i)
    /// modulo 2^16; valid range 1..kMaxHistoryLength.
    std::size_t historyLength = 16;

    /// Initial/reload value of RemainingTicks (the inactivity watchdog).
    /// A periodic @ref VectorRecovery::tick decrements it; reaching zero
    /// runs the timeout reset and returns the instance to TakeAny.
    /// Set to 0 to disable the timeout watchdog.
    uint32_t resetTicks = 0;

    /// frerSeqRcvyTakeNoSequence: when true, frames without an R-TAG are
    /// passed instead of discarded.
    bool acceptTagless = false;

    /// Individual Recovery (IEEE 802.1CB 7.5) semantics: when true the
    /// reset watchdog is re-armed even by discarded frames; by default it
    /// is re-armed only by accepted frames.
    bool restartTimerOnDiscard = false;
};

/// IEEE 802.1CB-2017 Vector Recovery Algorithm (7.4.3.4) with the
/// ShiftSequenceHistory helper (7.4.3.6) and the TakeAny / RemainingTicks
/// timeout reset (7.4.3.3).
///
/// The bitmap semantics follow the standard pseudocode exactly:
/// - TakeAny: the first frame after reset is accepted unconditionally,
///   RecovSeqNum is anchored to it and history bit 0 is set.
/// - delta > 0: the window advances delta positions (delta-1 zero shifts
///   for crossed "not seen" sequences, one seen shift for the frame);
///   crossed bits are inserted as 0 and bits shifted past the end are
///   evicted (an evicted 0 is counted as a lost packet).
/// - delta == 0: bit 0 is already set, so the frame is a duplicate.
/// - delta < 0 with -delta < HistoryLength: bit (-delta) set means
///   duplicate; otherwise the late frame is accepted and the bit set.
/// - delta < 0 with -delta >= HistoryLength: the frame is stale and is
///   discarded.
class VectorRecovery {
public:
    static constexpr std::size_t kMaxHistoryLength = 1024;

    explicit VectorRecovery(VectorRecoveryConfig config = {});

    /// Process one R-TAG sequence number received from the merged stream.
    RecoveryResult process(uint16_t sequence);

    /// Process a frame that carries no R-TAG sequence number.
    RecoveryResult processTagless();

    /// Advance the watchdog by one tick. Returns true when the timeout
    /// reset fired on this tick.
    bool tick();

    /// Advance the watchdog by @p ticks ticks.
    void advanceTicks(uint32_t ticks);

    /// SequenceRecoveryReset (7.4.3.3): re-initialise algorithm state
    /// (RecovSeqNum = 0xFFFF, all history bits clear, TakeAny = true) and
    /// re-arm the watchdog. Cumulative counters are preserved.
    void reset();

    // --- Standard state variables (names kept from IEEE 802.1CB) ---
    uint16_t RecovSeqNum() const { return recovSeqNum_; }
    bool TakeAny() const { return takeAny_; }
    uint32_t RemainingTicks() const { return remainingTicks_; }
    std::size_t HistoryLength() const { return config_.historyLength; }
    const VectorRecoveryConfig& config() const { return config_; }
    const RecoveryCounters& counters() const { return counters_; }

    /// Read one bitmap bit. Index i corresponds to sequence
    /// (RecovSeqNum - i) modulo 2^16; index 0 is RecovSeqNum itself.
    bool historyBit(std::size_t index) const;

    /// Snapshot of the whole bitmap as 0/1 bytes (index 0 first).
    std::vector<uint8_t> historySnapshot() const;

private:
    void armTimer();
    void resetStateToTakeAny();
    void shiftHistoryOne(int newZeroValue);
    void setHistoryBit(std::size_t index, bool value);
    void noteDiscard();

    VectorRecoveryConfig config_;
    uint16_t recovSeqNum_ = 0xFFFFU;
    bool takeAny_ = true;
    uint32_t remainingTicks_ = 0;
    std::vector<uint64_t> historyWords_;
    RecoveryCounters counters_;
};

/// Configuration of the Match Recovery Algorithm (7.4.3.5).
struct MatchRecoveryConfig {
    uint32_t resetTicks = 0;
    bool acceptTagless = false;
    bool restartTimerOnDiscard = false;
};

/// IEEE 802.1CB-2017 Match Recovery Algorithm (7.4.3.5).
///
/// The match algorithm only eliminates the duplicate of the immediately
/// preceding accepted sequence: a frame whose 16-bit sequence number
/// equals the last accepted one is discarded; any other sequence is
/// accepted and becomes the new comparison value. Equality is naturally
/// wrap-safe (0xFFFF compares equal only to 0xFFFF). Out-of-order frames
/// separated by another sequence are not eliminated, which is the known
/// limitation of MRA versus VRA.
class MatchRecovery {
public:
    explicit MatchRecovery(MatchRecoveryConfig config = {});

    RecoveryResult process(uint16_t sequence);
    RecoveryResult processTagless();

    bool tick();
    void advanceTicks(uint32_t ticks);
    void reset();

    /// False until the first frame has anchored the instance (TakeAny).
    bool primed() const { return primed_; }
    uint16_t lastSequence() const { return lastSeq_; }
    uint32_t RemainingTicks() const { return remainingTicks_; }
    const MatchRecoveryConfig& config() const { return config_; }
    const RecoveryCounters& counters() const { return counters_; }

private:
    void armTimer();
    void resetStateToTakeAny();
    void noteDiscard();

    MatchRecoveryConfig config_;
    bool primed_ = false;
    uint16_t lastSeq_ = 0xFFFFU;
    uint32_t remainingTicks_ = 0;
    RecoveryCounters counters_;
};

} // namespace frer
