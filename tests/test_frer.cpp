// Deterministic event tests for the embeddable IEEE 802.1CB-2017 FRER
// module. Zero third-party dependencies: a tiny assertion harness plus
// explicit event scripts covering:
//   1. R-TAG codec + 16-bit sequence generation / multi-path replicas
//   2. 16-bit wrap 0xFFFE -> 0x0002 with out-of-order duplicate elimination
//   3. Vector window boundary sudden-jump recovery
//   4. Watchdog timeout returning the vector instance to TakeAny
//   5. Match recovery consecutive-identical interception
//   6. Single member-path fiber cut -> latent error alarm + reset

#include "frer/frer.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

void checkTrue(bool condition, const char* expression, const char* file, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("    CHECK FAILED %s:%d: %s\n", file, line, expression);
    }
}

template <typename Actual, typename Expected>
void checkEqual(const Actual& actual, const Expected& expected,
                const char* actualExpression, const char* expectedExpression,
                const char* file, int line) {
    ++g_checks;
    if (!(actual == expected)) {
        ++g_failures;
        std::printf("    CHECK FAILED %s:%d: %s != %s\n", file, line,
                    actualExpression, expectedExpression);
    }
}

#define CHECK(condition) \
    ::checkTrue(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

#define CHECK_EQ(actual, expected) \
    ::checkEqual((actual), (expected), #actual, #expected, __FILE__, __LINE__)

void printRx(uint16_t sequence, const frer::RecoveryResult& result) {
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%04X", static_cast<unsigned>(sequence));
    std::printf("      RX 0x%s -> %-22s delta=%5d%s%s\n", hex,
                 result.verdictName(), result.delta,
                 result.takeAnyAnchor ? "  [TakeAny anchor]" : "",
                 result.outOfOrder ? "  [out-of-order]" : "");
}

frer::RecoveryResult expectVectorRx(frer::VectorRecovery& recovery,
                                    uint16_t sequence,
                                    frer::RecoveryVerdict wanted,
                                    bool wantedOutOfOrder = false,
                                    bool wantedAnchor = false) {
    frer::RecoveryResult result = recovery.process(sequence);
    printRx(sequence, result);
    CHECK_EQ(result.verdict, wanted);
    CHECK_EQ(result.outOfOrder, wantedOutOfOrder);
    CHECK_EQ(result.takeAnyAnchor, wantedAnchor);
    return result;
}

// ---------------------------------------------------------------------------
// 1. R-TAG wire codec and sequence generation
// ---------------------------------------------------------------------------

void testRtagCodec() {
    std::printf("[TEST] R-TAG encode/decode (EtherType 0xF1C1, BE16 fields)\n");

    const frer::RTag tag = frer::RTag::make(0xFFFE);
    const std::vector<uint8_t> bytes = tag.encode();
    const uint8_t expected[6] = {0xF1, 0xC1, 0x00, 0x00, 0xFF, 0xFE};
    CHECK_EQ(bytes.size(), static_cast<std::size_t>(6));
    CHECK(std::memcmp(bytes.data(), expected, sizeof(expected)) == 0);
    CHECK(tag.isValid());
    CHECK(tag.isCanonical());

    frer::RTag decoded;
    CHECK(frer::RTag::decode(expected, sizeof(expected), decoded));
    CHECK_EQ(decoded.etherType, static_cast<uint16_t>(0xF1C1U));
    CHECK_EQ(decoded.reserved, static_cast<uint16_t>(0U));
    CHECK_EQ(decoded.sequence, static_cast<uint16_t>(0xFFFEU));

    const std::vector<uint8_t> wrapBytes = frer::RTag::make(0x0002).encode();
    const uint8_t expectedWrap[6] = {0xF1, 0xC1, 0x00, 0x00, 0x00, 0x02};
    CHECK(std::memcmp(wrapBytes.data(), expectedWrap, sizeof(expectedWrap)) == 0);

    const uint8_t badEtherType[6] = {0x12, 0x34, 0x00, 0x00, 0x00, 0x01};
    CHECK(!frer::RTag::decode(badEtherType, sizeof(badEtherType), decoded));
    CHECK(!frer::RTag::decode(expected, 4, decoded));
    CHECK(!frer::RTag::decode(nullptr, 6, decoded));

    uint8_t buffer[8] = {};
    CHECK_EQ(tag.encodeInto(buffer, sizeof(buffer)), frer::kRtagHeaderSize);
    CHECK(std::memcmp(buffer, expected, 6) == 0);
    CHECK_EQ(tag.encodeInto(buffer, 5), static_cast<std::size_t>(0));

    const frer::RTag reservedTag = frer::RTag::make(1, 0xABCD);
    CHECK(reservedTag.isValid());
    CHECK(!reservedTag.isCanonical());
    frer::RTag reservedDecoded;
    CHECK(frer::RTag::decode(reservedTag.encode(), reservedDecoded));
    CHECK_EQ(reservedDecoded.reserved, static_cast<uint16_t>(0xABCDU));
    CHECK_EQ(reservedDecoded.sequence, static_cast<uint16_t>(1U));
}

void testSignedDeltaAndGenerator() {
    std::printf("[TEST] modulo-2^16 signed delta and 16-bit generator wrap\n");

    CHECK_EQ(frer::signedSequenceDelta(0xFFFE, 0x0002), 4);
    CHECK_EQ(frer::signedSequenceDelta(0x0002, 0xFFFE), -4);
    CHECK_EQ(frer::signedSequenceDelta(0xFFFF, 0x0000), 1);
    CHECK_EQ(frer::signedSequenceDelta(0x0000, 0xFFFF), -1);
    CHECK_EQ(frer::signedSequenceDelta(0x0000, 0x8000), -32768);
    CHECK_EQ(frer::signedSequenceDelta(0x8000, 0x0000), -32768);
    CHECK_EQ(frer::signedSequenceDelta(0x7FFF, 0x8000), 1);
    CHECK_EQ(frer::signedSequenceDelta(0x8000, 0x7FFF), -1);
    CHECK_EQ(frer::signedSequenceDelta(0x1234, 0x1234), 0);

    frer::SequenceGenerator generator(0xFFFE);
    CHECK_EQ(generator.nextSequence(), static_cast<uint16_t>(0xFFFEU));
    CHECK_EQ(generator.nextSequence(), static_cast<uint16_t>(0xFFFFU));
    CHECK_EQ(generator.nextSequence(), static_cast<uint16_t>(0x0000U));
    CHECK_EQ(generator.nextSequence(), static_cast<uint16_t>(0x0001U));
    CHECK_EQ(generator.nextSequence(), static_cast<uint16_t>(0x0002U));
    CHECK_EQ(generator.current(), static_cast<uint16_t>(0x0003U));
    CHECK_EQ(generator.issuedCount(), static_cast<uint64_t>(5));
    generator.reset(0x0010);
    CHECK_EQ(generator.nextSequence(), static_cast<uint16_t>(0x0010U));
}

void testTransmitterReplicasAndFrameHelpers() {
    std::printf("[TEST] transmitter multi-path replicas share one sequence\n");

    frer::FrerTransmitter transmitter(0xFFFE);
    std::vector<frer::Replica> replicas =
        transmitter.fanOut(std::vector<uint32_t>{1U, 2U});
    CHECK_EQ(replicas.size(), static_cast<std::size_t>(2));
    CHECK_EQ(replicas[0].sequence, static_cast<uint16_t>(0xFFFEU));
    CHECK_EQ(replicas[1].sequence, static_cast<uint16_t>(0xFFFEU));
    CHECK_EQ(replicas[0].pathId, 1U);
    CHECK_EQ(replicas[1].pathId, 2U);
    const uint8_t expectedTag[6] = {0xF1, 0xC1, 0x00, 0x00, 0xFF, 0xFE};
    CHECK_EQ(replicas[0].rtag.size(), frer::kRtagHeaderSize);
    CHECK(std::memcmp(replicas[0].rtag.data(), expectedTag, 6) == 0);
    CHECK(std::memcmp(replicas[1].rtag.data(), expectedTag, 6) == 0);

    std::vector<frer::Replica> next = transmitter.fanOut(2U);
    CHECK_EQ(next.size(), static_cast<std::size_t>(2));
    CHECK_EQ(next[0].sequence, static_cast<uint16_t>(0xFFFFU));
    CHECK_EQ(next[1].sequence, static_cast<uint16_t>(0xFFFFU));
    CHECK_EQ(next[0].pathId, 0U);
    CHECK_EQ(next[1].pathId, 1U);

    // Full Ethernet frame placement: R-TAG at offset 12 after DA+SA and
    // before the original EtherType.
    const std::vector<uint8_t> frame = {
        0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, // destination MAC
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, // source MAC
        0x88, 0x99,                         // original EtherType
        0x01, 0x02, 0x03};                  // payload
    const std::vector<uint8_t> tagged =
        frer::insertRTagAfterMacs(frame, frer::RTag::make(0x1234));
    CHECK_EQ(tagged.size(), frame.size() + frer::kRtagHeaderSize);
    frer::RTag parsed;
    CHECK(frer::parseRTagFromEthernet(tagged, parsed));
    CHECK_EQ(parsed.sequence, static_cast<uint16_t>(0x1234U));
    CHECK_EQ(tagged[12], 0xF1);
    CHECK_EQ(tagged[13], 0xC1);
    CHECK_EQ(tagged[18], 0x88); // original EtherType survives after the tag
    CHECK_EQ(tagged[19], 0x99);
    CHECK(frer::parseRTagFromEthernet(frame, parsed) == false);
}

// ---------------------------------------------------------------------------
// 2. Mandated scenario: 16-bit wrap 0xFFFE -> 0x0002 with reordering and
//    duplicate elimination across the wrap.
// ---------------------------------------------------------------------------

void testVectorWrapReorderElimination() {
    std::printf("[SCENARIO] vector recovery: wrap 0xFFFE -> 0x0002 + OOO dedup\n");

    frer::VectorRecoveryConfig config;
    config.historyLength = 16;
    config.resetTicks = 0; // deterministic script: watchdog disabled
    frer::VectorRecovery recovery(config);

    // First copy of frame 0xFFFE anchors TakeAny; its path-B twin is a
    // consecutive duplicate.
    expectVectorRx(recovery, 0xFFFE, frer::RecoveryVerdict::Passed,
                   false, true);
    expectVectorRx(recovery, 0xFFFE, frer::RecoveryVerdict::DuplicateDiscarded);

    // The sender wraps: 0xFFFE + 4 == 0x0002 (crossing FFFF/0000/0001).
    // delta is +4, so the window advances and the three crossed positions
    // are cleared (inserted as unseen zeros).
    expectVectorRx(recovery, 0x0002, frer::RecoveryVerdict::Passed);
    CHECK_EQ(recovery.RecovSeqNum(), static_cast<uint16_t>(0x0002U));
    CHECK(!recovery.TakeAny());
    CHECK(recovery.historyBit(0));  // 0x0002 seen
    CHECK(!recovery.historyBit(1));  // crossed 0x0001
    CHECK(!recovery.historyBit(2));  // crossed 0x0000
    CHECK(!recovery.historyBit(3));  // crossed 0xFFFF
    CHECK(recovery.historyBit(4));   // old RecovSeqNum 0xFFFE moved to bit 4

    // Slow-path replicas of the crossed frames arrive out of order: each
    // first arrival is accepted inside the window, its twin eliminated.
    expectVectorRx(recovery, 0xFFFF, frer::RecoveryVerdict::Passed, true);
    expectVectorRx(recovery, 0xFFFF, frer::RecoveryVerdict::DuplicateDiscarded);
    expectVectorRx(recovery, 0x0000, frer::RecoveryVerdict::Passed, true);
    expectVectorRx(recovery, 0x0000, frer::RecoveryVerdict::DuplicateDiscarded);
    expectVectorRx(recovery, 0x0001, frer::RecoveryVerdict::Passed, true);
    expectVectorRx(recovery, 0x0001, frer::RecoveryVerdict::DuplicateDiscarded);

    // Delayed twin of the wrap-jump frame itself (delta 0).
    expectVectorRx(recovery, 0x0002, frer::RecoveryVerdict::DuplicateDiscarded);

    // Delayed replica of the pre-wrap anchor: signed delta -4 lands on the
    // bit that carried 0xFFFE through the window slide.
    expectVectorRx(recovery, 0xFFFE, frer::RecoveryVerdict::DuplicateDiscarded);

    // An even older unseen sequence still inside the window is accepted OOO.
    expectVectorRx(recovery, 0xFFFD, frer::RecoveryVerdict::Passed, true);

    const frer::RecoveryCounters& counters = recovery.counters();
    CHECK_EQ(counters.passed, static_cast<uint64_t>(6));
    CHECK_EQ(counters.duplicateDiscards, static_cast<uint64_t>(6));
    CHECK_EQ(counters.staleDiscards, static_cast<uint64_t>(0));
    CHECK_EQ(counters.outOfOrderPassed, static_cast<uint64_t>(4));
    CHECK_EQ(counters.discardedPackets(), static_cast<uint64_t>(6));
    CHECK_EQ(recovery.historySnapshot().size(), static_cast<std::size_t>(16));
}

// ---------------------------------------------------------------------------
// 3. Window boundary sudden-jump recovery
// ---------------------------------------------------------------------------

void testVectorWindowBoundaryJump() {
    std::printf("[SCENARIO] vector recovery: history boundary sudden jump\n");

    frer::VectorRecoveryConfig config;
    config.historyLength = 4; // tiny window makes the boundary explicit
    config.resetTicks = 0;
    frer::VectorRecovery recovery(config);

    expectVectorRx(recovery, 100, frer::RecoveryVerdict::Passed, false, true);
    expectVectorRx(recovery, 101, frer::RecoveryVerdict::Passed);
    expectVectorRx(recovery, 102, frer::RecoveryVerdict::Passed);
    expectVectorRx(recovery, 103, frer::RecoveryVerdict::Passed);

    std::vector<uint8_t> full = recovery.historySnapshot();
    CHECK_EQ(full[0], 1U);
    CHECK_EQ(full[1], 1U);
    CHECK_EQ(full[2], 1U);
    CHECK_EQ(full[3], 1U);

    // Sudden forward jump exactly one window length (103 -> 107, delta 4):
    // the standard shift loop refreshes the whole bitmap and accepts the
    // newer frame instead of sticking or resetting.
    expectVectorRx(recovery, 107, frer::RecoveryVerdict::Passed);
    CHECK_EQ(recovery.RecovSeqNum(), static_cast<uint16_t>(107U));
    std::vector<uint8_t> afterJump = recovery.historySnapshot();
    CHECK_EQ(afterJump[0], 1U);
    CHECK_EQ(afterJump[1], 0U); // crossed 106
    CHECK_EQ(afterJump[2], 0U); // crossed 105
    CHECK_EQ(afterJump[3], 0U); // crossed 104

    // Recovery after the boundary jump: crossed late frames are still
    // accepted once and their replicas eliminated.
    expectVectorRx(recovery, 106, frer::RecoveryVerdict::Passed, true);
    expectVectorRx(recovery, 106, frer::RecoveryVerdict::DuplicateDiscarded);
    expectVectorRx(recovery, 104, frer::RecoveryVerdict::Passed, true);
    expectVectorRx(recovery, 104, frer::RecoveryVerdict::DuplicateDiscarded);

    // Exactly one window behind the new RecovSeqNum (107 - 103 == 4 == L)
    // is outside the bitmap: stale discard.
    expectVectorRx(recovery, 103, frer::RecoveryVerdict::StaleDiscarded);

    // Twin of the current anchor is still a duplicate.
    expectVectorRx(recovery, 107, frer::RecoveryVerdict::DuplicateDiscarded);

    // A jump beyond the window (107 -> 112, delta 5 > L) also re-anchors
    // cleanly and keeps accepting traffic.
    expectVectorRx(recovery, 112, frer::RecoveryVerdict::Passed);
    expectVectorRx(recovery, 111, frer::RecoveryVerdict::Passed, true);
    expectVectorRx(recovery, 108, frer::RecoveryVerdict::StaleDiscarded);

    const frer::RecoveryCounters& counters = recovery.counters();
    // 100..103 (4) + 107 (1) + 106/104 (2) + 112 (1) + 111 (1) = 9 passed
    CHECK_EQ(counters.passed, static_cast<uint64_t>(9));
    // 106 twin, 104 twin, 107 twin = 3 duplicates
    CHECK_EQ(counters.duplicateDiscards, static_cast<uint64_t>(3));
    // 103 at boundary -L and 108 at 112-108=4 == L
    CHECK_EQ(counters.staleDiscards, static_cast<uint64_t>(2));
    CHECK_EQ(counters.outOfOrderPassed, static_cast<uint64_t>(3));
}

// ---------------------------------------------------------------------------
// 4. Watchdog timeout returns the instance to TakeAny
// ---------------------------------------------------------------------------

void testVectorTimeoutReturnsTakeAny() {
    std::printf("[SCENARIO] vector recovery: RemainingTicks timeout -> TakeAny\n");

    frer::VectorRecoveryConfig config;
    config.historyLength = 8;
    config.resetTicks = 3;
    frer::VectorRecovery recovery(config);

    CHECK(recovery.TakeAny());
    CHECK_EQ(recovery.RemainingTicks(), 3U);

    expectVectorRx(recovery, 10, frer::RecoveryVerdict::Passed, false, true);
    CHECK_EQ(recovery.RemainingTicks(), 3U); // accepted frame re-arms
    expectVectorRx(recovery, 11, frer::RecoveryVerdict::Passed);
    CHECK_EQ(recovery.RecovSeqNum(), static_cast<uint16_t>(11U));

    CHECK(!recovery.tick());
    CHECK_EQ(recovery.RemainingTicks(), 2U);
    CHECK(!recovery.tick());
    CHECK_EQ(recovery.RemainingTicks(), 1U);
    CHECK(recovery.tick()); // third tick reaches zero -> timeout reset

    CHECK(recovery.TakeAny());
    CHECK_EQ(recovery.RemainingTicks(), 3U); // watchdog re-armed
    CHECK_EQ(recovery.counters().timeouts, static_cast<uint64_t>(1));
    CHECK_EQ(recovery.counters().resets, static_cast<uint64_t>(1));
    for (std::size_t i = 0; i < 8; ++i) {
        CHECK(!recovery.historyBit(i));
    }

    // Any sequence re-anchors after timeout, even one unrelated to the
    // pre-timeout RecovSeqNum.
    expectVectorRx(recovery, 0x1234, frer::RecoveryVerdict::Passed, false, true);
    CHECK_EQ(recovery.RecovSeqNum(), static_cast<uint16_t>(0x1234U));
    CHECK(!recovery.TakeAny());
    CHECK(recovery.historyBit(0));

    // By default discarded frames do not re-arm the watchdog (group
    // recovery); the accepted anchor already loaded RemainingTicks=3.
    expectVectorRx(recovery, 0x1234, frer::RecoveryVerdict::DuplicateDiscarded);
    CHECK_EQ(recovery.RemainingTicks(), 3U);
    CHECK(!recovery.tick());
    CHECK_EQ(recovery.RemainingTicks(), 2U);

    // Management reset preserves cumulative statistics but re-enters TakeAny.
    const uint64_t passedBeforeReset = recovery.counters().passed;
    recovery.reset();
    CHECK(recovery.TakeAny());
    CHECK_EQ(recovery.counters().passed, passedBeforeReset);
    CHECK_EQ(recovery.counters().resets, static_cast<uint64_t>(2));

    // resetTicks == 0 disables the watchdog entirely.
    frer::VectorRecoveryConfig disabled;
    disabled.resetTicks = 0;
    frer::VectorRecovery idle(disabled);
    idle.process(1);
    CHECK(!idle.tick());
    idle.advanceTicks(1000);
    CHECK(!idle.TakeAny());
    CHECK_EQ(idle.counters().timeouts, static_cast<uint64_t>(0));

    // Individual-recovery style config re-arms on discards too.
    frer::VectorRecoveryConfig individual;
    individual.resetTicks = 2;
    individual.restartTimerOnDiscard = true;
    frer::VectorRecovery individualRecovery(individual);
    individualRecovery.process(7); // anchor, Remaining=2
    individualRecovery.tick();     // Remaining=1
    individualRecovery.process(7); // duplicate discard re-arms -> Remaining=2
    CHECK_EQ(individualRecovery.RemainingTicks(), 2U);
}

// ---------------------------------------------------------------------------
// 5. Match Recovery: only consecutive identical sequences are blocked
// ---------------------------------------------------------------------------

void testMatchRecovery() {
    std::printf("[TEST] match recovery: consecutive identical sequence only\n");

    frer::MatchRecovery recovery;

    frer::RecoveryResult first = recovery.process(10);
    CHECK(first.passed());
    CHECK(first.takeAnyAnchor);
    CHECK(recovery.primed());
    CHECK_EQ(recovery.lastSequence(), static_cast<uint16_t>(10U));

    CHECK_EQ(recovery.process(10).verdict,
             frer::RecoveryVerdict::DuplicateDiscarded);
    CHECK_EQ(recovery.process(11).verdict, frer::RecoveryVerdict::Passed);
    CHECK_EQ(recovery.process(11).verdict,
             frer::RecoveryVerdict::DuplicateDiscarded);
    CHECK_EQ(recovery.process(12).verdict, frer::RecoveryVerdict::Passed);

    // The known MRA limitation: a repeat separated by another sequence is
    // not recognised as a duplicate.
    CHECK_EQ(recovery.process(10).verdict, frer::RecoveryVerdict::Passed);

    CHECK_EQ(recovery.counters().passed, static_cast<uint64_t>(4));
    CHECK_EQ(recovery.counters().duplicateDiscards, static_cast<uint64_t>(2));

    // Equality is wrap-safe.
    recovery.reset();
    CHECK(!recovery.primed());
    CHECK_EQ(recovery.process(0xFFFF).verdict, frer::RecoveryVerdict::Passed);
    CHECK_EQ(recovery.process(0xFFFF).verdict,
             frer::RecoveryVerdict::DuplicateDiscarded);
    CHECK_EQ(recovery.process(0x0000).verdict, frer::RecoveryVerdict::Passed);
    CHECK_EQ(recovery.process(0x0000).verdict,
             frer::RecoveryVerdict::DuplicateDiscarded);

    // Match instances share the timeout/TakeAny reset framework.
    frer::MatchRecoveryConfig timedConfig;
    timedConfig.resetTicks = 2;
    frer::MatchRecovery timed(timedConfig);
    timed.process(1);
    CHECK(!timed.tick()); // RemainingTicks 2 -> 1, no timeout
    CHECK(timed.tick());  // RemainingTicks 1 -> 0: timeout -> TakeAny
    CHECK(!timed.primed());
    CHECK_EQ(timed.counters().timeouts, static_cast<uint64_t>(1));
    CHECK_EQ(timed.process(999).verdict, frer::RecoveryVerdict::Passed);
    CHECK(timed.primed());
}

// ---------------------------------------------------------------------------
// 6. Latent error detection: silent single-path fiber cut alarms and resets
// ---------------------------------------------------------------------------

void testLatentSinglePathFiberCut() {
    std::printf("[SCENARIO] latent detection: single-path fiber cut alarm\n");

    frer::VectorRecoveryConfig vectorConfig;
    vectorConfig.historyLength = 16;
    vectorConfig.resetTicks = 0;
    frer::VectorRecovery recovery(vectorConfig);

    frer::LatentErrorConfig ledConfig;
    ledConfig.paths = 2;
    ledConfig.testPeriodTicks = 1;
    ledConfig.baselinePeriodTicks = 100000; // baseline pinned explicitly
    ledConfig.differenceThreshold = 5;
    ledConfig.requiredConsecutiveTests = 3; // persist ~3 test cycles
    frer::LatentErrorDetector led(ledConfig);

    uint32_t alarmCallbacks = 0;
    led.setAlarmCallback([&alarmCallbacks](const frer::LatentErrorStatus& status) {
        ++alarmCallbacks;
        std::printf("      !!! SIGNAL_LATENT_ERROR raised "
                    "(deviation=%lld, P=%llu D=%llu)\n",
                    static_cast<long long>(status.deviation),
                    static_cast<unsigned long long>(status.passed),
                    static_cast<unsigned long long>(status.discarded));
    });

    // Healthy dual-path operation: 20 frames, one pass + one duplicate each.
    for (uint16_t seq = 0; seq < 20; ++seq) {
        CHECK(recovery.process(seq).passed());
        CHECK_EQ(recovery.process(seq).verdict,
                 frer::RecoveryVerdict::DuplicateDiscarded);
    }
    CHECK_EQ(recovery.counters().passed, static_cast<uint64_t>(20));
    CHECK_EQ(recovery.counters().duplicateDiscards, static_cast<uint64_t>(20));

    led.observe(recovery.counters());
    led.refreshBaseline(); // CurBaseDifference = 20*(2-1) - 20 = 0
    CHECK_EQ(led.status().CurBaseDifference, static_cast<int64_t>(0));
    CHECK(!led.alarmActive());

    // Five more healthy batches of four dual-path frames: balance stays 0.
    for (int cycle = 0; cycle < 5; ++cycle) {
        for (int i = 0; i < 4; ++i) {
            const uint16_t seq = static_cast<uint16_t>(20 + cycle * 4 + i);
            CHECK(recovery.process(seq).passed());
            CHECK_EQ(recovery.process(seq).verdict,
                     frer::RecoveryVerdict::DuplicateDiscarded);
        }
        led.observe(recovery.counters());
        CHECK_EQ(led.tick(), frer::LatentEvent::TestNormal);
        CHECK_EQ(led.status().consecutiveViolations, 0U);
    }
    CHECK_EQ(recovery.counters().passed, static_cast<uint64_t>(40));
    CHECK_EQ(recovery.counters().discardedPackets(), static_cast<uint64_t>(40));
    CHECK_EQ(led.status().deviation, static_cast<int64_t>(0));

    // Fiber cut on member path B: only path-A copies keep arriving.
    // Violation cycle 1: +10 passed, no discards -> M = 50 - 40 = 10.
    for (int i = 0; i < 10; ++i) {
        CHECK(recovery.process(static_cast<uint16_t>(40 + i)).passed());
    }
    led.observe(recovery.counters());
    CHECK_EQ(led.tick(), frer::LatentEvent::TestViolation);
    CHECK_EQ(led.status().consecutiveViolations, 1U);
    CHECK_EQ(led.status().deviation, static_cast<int64_t>(10));
    CHECK(!led.alarmActive());

    // Violation cycle 2: +5 passed -> M = 55 - 40 = 15.
    for (int i = 0; i < 5; ++i) {
        CHECK(recovery.process(static_cast<uint16_t>(50 + i)).passed());
    }
    led.observe(recovery.counters());
    CHECK_EQ(led.tick(), frer::LatentEvent::TestViolation);
    CHECK_EQ(led.status().consecutiveViolations, 2U);
    CHECK(!led.alarmActive());

    // Violation cycle 3: +5 passed -> M = 60 - 40 = 20, deviation 20 > 5
    // and persistence reached -> alarm latches.
    for (int i = 0; i < 5; ++i) {
        CHECK(recovery.process(static_cast<uint16_t>(55 + i)).passed());
    }
    led.observe(recovery.counters());
    CHECK_EQ(led.tick(), frer::LatentEvent::AlarmRaised);
    CHECK(led.alarmActive());
    CHECK_EQ(alarmCallbacks, 1U);
    CHECK_EQ(led.status().consecutiveViolations, 3U);
    CHECK_EQ(led.status().deviation, static_cast<int64_t>(20));

    // Alarm is latched: continued imbalance keeps it active without another
    // rising-edge callback.
    for (int i = 0; i < 4; ++i) {
        CHECK(recovery.process(static_cast<uint16_t>(60 + i)).passed());
    }
    for (int i = 0; i < 6; ++i) {
        CHECK(recovery.process(static_cast<uint16_t>(64 + i)).passed());
    }
    led.observe(recovery.counters()); // P=70, D=40, M=30
    CHECK_EQ(led.tick(), frer::LatentEvent::TestViolation);
    CHECK(led.alarmActive());
    CHECK_EQ(alarmCallbacks, 1U);

    // Operator/maintenance reset: alarm clears and baseline re-anchors.
    led.resetLatentError();
    CHECK(!led.alarmActive());
    CHECK_EQ(led.status().latentErrorResets, static_cast<uint64_t>(1));
    CHECK_EQ(led.status().CurBaseDifference, led.status().currentDifference);
    CHECK_EQ(led.status().consecutiveViolations, 0U);

    // Path still cut but only +2 drift against the fresh baseline
    // (M 30 -> 32, deviation 2 <= threshold 5): no immediate re-alarm.
    for (int i = 0; i < 2; ++i) {
        CHECK(recovery.process(static_cast<uint16_t>(70 + i)).passed());
    }
    led.observe(recovery.counters());
    CHECK_EQ(led.tick(), frer::LatentEvent::TestNormal);
    CHECK(!led.alarmActive());

    // Sustained fault again: three violating cycles of +4 each
    // (deviation 6, 10, 14 > threshold 5) re-raise the alarm.
    for (int cycle = 0; cycle < 3; ++cycle) {
        for (int i = 0; i < 4; ++i) {
            const uint16_t seq = static_cast<uint16_t>(72 + cycle * 4 + i);
            CHECK(recovery.process(seq).passed());
        }
        led.observe(recovery.counters());
        const frer::LatentEvent event = led.tick();
        if (cycle < 2) {
            CHECK_EQ(event, frer::LatentEvent::TestViolation);
            CHECK(!led.alarmActive());
        } else {
            CHECK_EQ(event, frer::LatentEvent::AlarmRaised);
        }
    }
    CHECK(led.alarmActive());
    CHECK_EQ(alarmCallbacks, 2U);
    led.resetLatentError();
    CHECK_EQ(led.status().latentErrorResets, static_cast<uint64_t>(2));
}

void testLatentThresholdMultiPathAndScheduler() {
    std::printf("[TEST] latent threshold boundary, n=3 and tick scheduler\n");

    // Strict greater-than threshold with explicit test calls.
    frer::LatentErrorConfig config;
    config.testPeriodTicks = 0;
    config.baselinePeriodTicks = 0;
    config.differenceThreshold = 10;
    config.requiredConsecutiveTests = 1;
    frer::LatentErrorDetector detector(config);

    detector.updateCounters(100, 100); // M = 100*(2-1) - 100 = 0
    detector.refreshBaseline();
    detector.updateCounters(100, 90); // M = 10; deviation == threshold
    CHECK_EQ(detector.runLatentErrorTest(), frer::LatentEvent::TestNormal);
    CHECK_EQ(detector.status().consecutiveViolations, 0U);

    detector.updateCounters(100, 89); // M = 11; deviation > threshold
    CHECK_EQ(detector.runLatentErrorTest(), frer::LatentEvent::AlarmRaised);
    CHECK(detector.alarmActive());
    detector.resetLatentError();
    CHECK(!detector.alarmActive());

    // Three paths: healthy balance discards 2 per pass.
    frer::LatentErrorConfig threePathConfig;
    threePathConfig.paths = 3;
    threePathConfig.differenceThreshold = 2;
    threePathConfig.requiredConsecutiveTests = 1;
    frer::LatentErrorDetector threePath(threePathConfig);
    threePath.updateCounters(10, 20); // M = 10*2 - 20 = 0
    threePath.refreshBaseline();
    threePath.updateCounters(20, 20); // one of three paths silent
    CHECK_EQ(threePath.differenceMetric(20, 20), static_cast<int64_t>(20));
    CHECK_EQ(threePath.runLatentErrorTest(), frer::LatentEvent::AlarmRaised);
    CHECK(threePath.alarmActive());

    // Scheduler cadence: test every 3 ticks, baseline every 5 ticks over 6.
    frer::LatentErrorConfig scheduleConfig;
    scheduleConfig.testPeriodTicks = 3;
    scheduleConfig.baselinePeriodTicks = 5;
    scheduleConfig.differenceThreshold = 100000;
    frer::LatentErrorDetector scheduler(scheduleConfig);
    scheduler.updateCounters(0, 0);
    (void)scheduler.tick(6);
    CHECK_EQ(scheduler.status().testCount, static_cast<uint64_t>(2));
    CHECK_EQ(scheduler.status().baselineRefreshCount,
             static_cast<uint64_t>(1));
}

} // namespace

int main() {
    std::printf("============================================================\n");
    std::printf(" IEEE 802.1CB-2017 FRER C++17 static module - event tests\n");
    std::printf("============================================================\n");

    struct TestCase {
        const char* name;
        void (*function)();
    };

    const std::vector<TestCase> tests = {
        {"R-TAG codec", testRtagCodec},
        {"signed delta + sequence generator", testSignedDeltaAndGenerator},
        {"transmitter replicas + Ethernet helpers",
         testTransmitterReplicasAndFrameHelpers},
        {"wrap 0xFFFE->0x0002 reorder elimination",
         testVectorWrapReorderElimination},
        {"window boundary jump recovery", testVectorWindowBoundaryJump},
        {"timeout returns to TakeAny", testVectorTimeoutReturnsTakeAny},
        {"match recovery", testMatchRecovery},
        {"latent single-path fiber cut alarm/reset",
         testLatentSinglePathFiberCut},
        {"latent threshold / n=3 / scheduler",
         testLatentThresholdMultiPathAndScheduler},
    };

    int failuresBefore = 0;
    for (const TestCase& test : tests) {
        failuresBefore = g_failures;
        std::printf("\n=== %s ===\n", test.name);
        test.function();
        const int failedInTest = g_failures - failuresBefore;
        if (failedInTest == 0) {
            std::printf("  [PASS] %s\n", test.name);
        } else {
            std::printf("  [FAIL] %s (%d failed check(s))\n", test.name,
                        failedInTest);
        }
    }

    std::printf("\n------------------------------------------------------------\n");
    std::printf(" checks=%d failures=%d\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf(" ALL FRER DETERMINISTIC EVENT TESTS PASSED\n");
        return 0;
    }
    std::printf(" FRER TEST SUITE FAILED\n");
    return 1;
}
